/* cbench: drives an X11 compositor with a fixed load and counts the frames it presents.
 *
 * It listens for PresentCompleteNotify on the Composite overlay window, which is where
 * both ccomp (Vulkan WSI) and picom (GLX) put their frames, so it sees every frame that
 * reached the screen and when (ust, CLOCK_MONOTONIC microseconds).
 *
 * usage: cbench SCENARIO SECONDS     prints one line of JSON
 *   idle      no windows of its own
 *   latency   1280x720 window recoloured 10 times a second; time from the X server
 *             having the damage to the first frame presented after it
 *   damage    1280x720 window recoloured 120 times a second (faster than the screen)
 *   small     64 scattered 32x32 squares recoloured 120 times a second
 *   move      640x480 window moved round a circle 120 times a second
 *   mapcycle  a new window mapped every 400 ms and unmapped 200 ms later
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xcb/composite.h>
#include <xcb/present.h>
#include <xcb/xcb.h>

static xcb_connection_t *c;
static xcb_screen_t *scr;
static uint8_t present_op;
static long frames;
static uint64_t first_ust, last_ust;
static double lat[4096];
static int nlat;
static uint64_t pending; /* damage time waiting for its frame, 0 if none */

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000ull + t.tv_nsec / 1000;
}

static void sync_server(void) { free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL)); }

static void drain(void) {
    xcb_generic_event_t *e;
    while ((e = xcb_poll_for_event(c))) {
        if ((e->response_type & 0x7f) == XCB_GE_GENERIC) {
            xcb_ge_generic_event_t *g = (void *)e;
            if (g->extension == present_op && g->event_type == XCB_PRESENT_COMPLETE_NOTIFY) {
                xcb_present_complete_notify_event_t *p = (void *)e;
                if (p->kind == XCB_PRESENT_COMPLETE_KIND_PIXMAP) {
                    if (!frames) first_ust = p->ust;
                    last_ust = p->ust;
                    frames++;
                    if (pending && p->ust >= pending && nlat < 4096) {
                        lat[nlat++] = (p->ust - pending) / 1000.0;
                        pending = 0;
                    }
                }
            }
        }
        free(e);
    }
}

static xcb_window_t make_window(int x, int y, int w, int h, uint32_t color) {
    xcb_window_t win = xcb_generate_id(c);
    uint32_t v[] = {color, 1};
    xcb_create_window(c, XCB_COPY_FROM_PARENT, win, scr->root, x, y, w, h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                      scr->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT, v);
    const char *name = "cbench";
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, strlen(name), name);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, 14, "cbench\0cbench");
    xcb_map_window(c, win);
    return win;
}

static void fill(xcb_window_t win, xcb_gcontext_t gc, uint32_t color, int x, int y, int w, int h) {
    xcb_change_gc(c, gc, XCB_GC_FOREGROUND, &color);
    xcb_rectangle_t r = {x, y, w, h};
    xcb_poly_fill_rectangle(c, win, gc, 1, &r);
}

static int cmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: cbench idle|latency|damage|small|move|mapcycle SECONDS\n");
        return 2;
    }
    const char *sc = argv[1];
    double secs = atof(argv[2]);
    c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) return fprintf(stderr, "cbench: no display\n"), 1;
    scr = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    const xcb_query_extension_reply_t *pe = xcb_get_extension_data(c, &xcb_present_id);
    if (!pe || !pe->present) return fprintf(stderr, "cbench: no Present\n"), 1;
    present_op = pe->major_opcode;
    free(xcb_present_query_version_reply(c, xcb_present_query_version(c, 1, 2), NULL));
    free(xcb_composite_query_version_reply(c, xcb_composite_query_version(c, 0, 4), NULL));
    xcb_composite_get_overlay_window_reply_t *ov =
        xcb_composite_get_overlay_window_reply(c, xcb_composite_get_overlay_window(c, scr->root), NULL);
    xcb_window_t cow = ov->overlay_win;
    free(ov);
    xcb_present_select_input(c, xcb_generate_id(c), cow, XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY);

    int W = scr->width_in_pixels, H = scr->height_in_pixels;
    xcb_window_t win = 0;
    xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_create_gc(c, gc, scr->root, 0, NULL);
    int mw = 640, mh = 480;
    if (!strcmp(sc, "latency") || !strcmp(sc, "damage") || !strcmp(sc, "small"))
        win = make_window((W - 1280) / 2, (H - 720) / 2, 1280, 720, 0x202020);
    else if (!strcmp(sc, "move"))
        win = make_window(W / 2 - mw / 2, H / 2 - mh / 2, mw, mh, 0x3060a0);
    else if (strcmp(sc, "idle") && strcmp(sc, "mapcycle"))
        return fprintf(stderr, "cbench: unknown scenario %s\n", sc), 2;
    sync_server();

    /* let open animations finish and the screen settle */
    for (uint64_t t0 = now_us(); now_us() - t0 < 1500000;) {
        drain();
        struct timespec s = {0, 5000000};
        nanosleep(&s, NULL);
    }
    frames = 0;
    nlat = 0;

    double hz = !strcmp(sc, "latency") ? 10 : !strcmp(sc, "mapcycle") ? 5 : 120;
    uint64_t period = 1e6 / hz, start = now_us(), next = start, end = start + secs * 1e6;
    long tick = 0, actions = 0;
    xcb_window_t cyc = 0;
    srand(1);
    while (now_us() < end) {
        if (!strcmp(sc, "latency") || !strcmp(sc, "damage")) {
            fill(win, gc, tick & 1 ? 0xe0e0e0 : 0x202020, 0, 0, 1280, 720);
            actions++;
        } else if (!strcmp(sc, "small")) {
            for (int i = 0; i < 64; i++) fill(win, gc, rand() & 0xffffff, rand() % (1280 - 32), rand() % (720 - 32), 32, 32);
            actions++;
        } else if (!strcmp(sc, "move")) {
            double a = tick * 2 * M_PI / 240;
            uint32_t xy[] = {W / 2 - mw / 2 + (int)(300 * cos(a)), H / 2 - mh / 2 + (int)(200 * sin(a))};
            xcb_configure_window(c, win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, xy);
            actions++;
        } else if (!strcmp(sc, "mapcycle")) {
            if (!(tick & 1)) {
                cyc = make_window(W / 2 - 400 + (tick % 7) * 40, H / 2 - 300, 800, 600, 0x40a060);
                actions++;
            } else if (cyc) {
                xcb_destroy_window(c, cyc);
                cyc = 0;
            }
        }
        xcb_flush(c);
        if (strcmp(sc, "idle")) {
            sync_server(); /* the server has now made the damage */
            if (!strcmp(sc, "latency")) pending = now_us();
        }
        tick++;
        next += period;
        while (now_us() < next) {
            drain();
            uint64_t n = now_us();
            if (n >= next) break;
            uint64_t d = next - n < 2000 ? next - n : 2000;
            struct timespec s = {0, d * 1000};
            nanosleep(&s, NULL);
        }
        drain();
    }
    if (cyc) xcb_destroy_window(c, cyc);
    double elapsed = (now_us() - start) / 1e6;

    qsort(lat, nlat, sizeof *lat, cmp);
    double mean = 0;
    for (int i = 0; i < nlat; i++) mean += lat[i];
    printf("{\"scenario\":\"%s\",\"seconds\":%.3f,\"actions\":%ld,\"frames\":%ld,\"fps\":%.2f", sc, elapsed, actions,
           frames, frames / elapsed);
    if (nlat)
        printf(",\"lat_n\":%d,\"lat_mean\":%.3f,\"lat_p50\":%.3f,\"lat_p95\":%.3f,\"lat_max\":%.3f", nlat, mean / nlat,
               lat[nlat / 2], lat[(int)(nlat * 0.95)], lat[nlat - 1]);
    printf("}\n");
    xcb_composite_release_overlay_window(c, scr->root);
    xcb_disconnect(c);
    return 0;
}
