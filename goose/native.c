/* native.c: the C side of ccomp.goose. What Goose cannot spell lives here: XCB's replies, Vulkan's
 * create infos (structs of pointers), the dma-buf ioctls and the signal handlers. It decides
 * nothing: ccomp.goose keeps the windows, works out what each frame draws and calls these verbs.
 * Vulkan handles cross as u64s; an image is the Img struct both sides declare alike. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <xcb/composite.h>
#include <xcb/damage.h>
#include <xcb/dri3.h>
#include <xcb/shape.h>
#include <xcb/sync.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#define VK_USE_PLATFORM_XCB_KHR
#include <vulkan/vulkan.h>

#include "goose.h"

/* ------------------------------------------------------- shared with ccomp.goose --- */
/* Goose packs structs; every field here is 4 or 8 bytes and in order, so C lays them out alike. */
typedef struct { uint64_t image, mem, view, set; int32_t w, h, dmabuf, fresh; } Img;
typedef struct { const uint8_t *data; int64_t len; } Bytes;
typedef struct { uint32_t *data; int64_t len; } U32s;
typedef struct { int32_t x, y, w, h; } Rect;
typedef struct { Rect *data; int64_t len; } Rects;
typedef struct { int32_t x, y, w, h, bw, depth, mapped, override, input_only; } Geom;
typedef struct { int32_t type; uint32_t window, other; int32_t x, y, w, h, bw, flag; uint32_t atom; } Event;
typedef struct { uint32_t root; int32_t w, h; } Screen;
typedef struct { int32_t format, can_blur, can_eink, bgra; } GpuInfo;
typedef struct {
    float rect[4], screen[2], radius, dim, shadow, sigma, shadow_off[2], opacity, margin, border, pad_, shadow_color[4];
    float uv[4], marker[4], grad[4];
    uint32_t bold_colors[8];
    float bloom[4], border_grad[8];
} Push;
typedef struct {
    float paper[4], ink[4], tone[4], step[4];
    int32_t size[2], swap, fresh;
} EinkPush;

enum { EV_OTHER, EV_DAMAGE, EV_SHAPE, EV_CREATE, EV_DESTROY, EV_REPARENT, EV_MAP, EV_UNMAP, EV_CONFIGURE, EV_CIRCULATE,
       EV_PROPERTY };
enum { PIPE_WIN, PIPE_GLASS, PIPE_BLUR, PIPE_BLOOM, PIPES };

static void die(const char *msg) {
    fprintf(stderr, "ccomp: %s\n", msg);
    exit(1);
}

#define VK(call)                                                                                                       \
    do {                                                                                                               \
        VkResult r_ = (call);                                                                                          \
        if (r_ != VK_SUCCESS) {                                                                                        \
            fprintf(stderr, "ccomp: %s failed: %d\n", #call, r_);                                                      \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

/* ---------------------------------------------------------------------------- X --- */
static xcb_connection_t *c;
static xcb_window_t root, overlay;
static uint8_t damage_event, shape_event; /* first events of DAMAGE and SHAPE; shape 0 without it */
static xcb_sync_fence_t copy_fence;       /* 0 without the SYNC extension */

bool x_connect(Screen *s) {
    c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) return false;
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    root = scr->root;
    s->root = root, s->w = scr->width_in_pixels, s->h = scr->height_in_pixels;
    return true;
}

uint32_t x_intern(Bytes name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)name.len, (const char *)name.data), NULL);
    xcb_atom_t a = r ? r->atom : XCB_NONE;
    free(r);
    return a;
}

/* First 32-bit value of a property, or 0. */
uint32_t x_prop32(uint32_t w, uint32_t prop) {
    xcb_get_property_reply_t *r = xcb_get_property_reply(c, xcb_get_property(c, 0, w, prop, XCB_ATOM_ANY, 0, 1), NULL);
    uint32_t v = r && xcb_get_property_value_length(r) >= 4 ? *(uint32_t *)xcb_get_property_value(r) : 0;
    free(r);
    return v;
}

void x_set_prop32(uint32_t w, uint32_t prop, uint32_t v) {
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, w, prop, XCB_ATOM_CARDINAL, 32, 1, &v);
}

/* The window has the property at all. */
bool x_has_prop(uint32_t w, uint32_t prop) {
    xcb_get_property_reply_t *p = xcb_get_property_reply(c, xcb_get_property(c, 0, w, prop, XCB_ATOM_ANY, 0, 0), NULL);
    bool has = p && p->type != XCB_NONE;
    free(p);
    return has;
}

/* WM_CLASS as it is stored: instance\0class\0. */
void x_wm_class(uint32_t w, gs_rref out) {
    xcb_get_property_reply_t *p = xcb_get_property_reply(c, xcb_get_property(c, 0, w, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 0, 64), NULL);
    if (p) gs_bld_append(out, xcb_get_property_value(p), xcb_get_property_value_length(p));
    free(p);
}

/* w's children, bottom to top, as many as fit in out; how many there are; -1 if w is gone. */
int64_t x_children(uint32_t w, U32s out) {
    xcb_query_tree_reply_t *t = xcb_query_tree_reply(c, xcb_query_tree(c, w), NULL);
    if (!t) return -1;
    int n = xcb_query_tree_children_length(t);
    xcb_window_t *kids = xcb_query_tree_children(t);
    for (int i = 0; i < n && i < out.len; i++) out.data[i] = kids[i];
    free(t);
    return n;
}

/* Attributes and geometry of a window. */
bool x_window(uint32_t id, Geom *out) {
    xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, id), NULL);
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(c, xcb_get_geometry(c, id), NULL);
    bool ok = a && g;
    if (ok)
        *out = (Geom){g->x, g->y, g->width, g->height, g->border_width, g->depth, a->map_state == XCB_MAP_STATE_VIEWABLE,
                      a->override_redirect, a->_class == XCB_WINDOW_CLASS_INPUT_ONLY};
    free(a), free(g);
    return ok;
}

/* Geometry of any drawable (the wallpaper's pixmap). */
bool x_geometry(uint32_t d, Geom *out) {
    xcb_get_geometry_reply_t *g = d ? xcb_get_geometry_reply(c, xcb_get_geometry(c, d), NULL) : NULL;
    if (g) *out = (Geom){g->x, g->y, g->width, g->height, g->border_width, g->depth, 1, 0, 0};
    free(g);
    return g != NULL;
}

/* The window's bounding shape: as many rectangles as fit in out; how many there are; -1 if none
 * could be read. */
int64_t x_shape_rects(uint32_t w, Rects out) {
    if (!shape_event) return -1;
    xcb_shape_get_rectangles_reply_t *r = xcb_shape_get_rectangles_reply(c, xcb_shape_get_rectangles(c, w, XCB_SHAPE_SK_BOUNDING), NULL);
    if (!r) return -1;
    xcb_rectangle_t *rs = xcb_shape_get_rectangles_rectangles(r);
    int n = xcb_shape_get_rectangles_rectangles_length(r);
    for (int i = 0; i < n && i < out.len; i++) out.data[i] = (Rect){rs[i].x, rs[i].y, rs[i].width, rs[i].height};
    free(r);
    return n;
}

bool x_has_shape(void) { return shape_event != 0; }

/* Damage on a window, every changed rectangle as it happens: nothing to subtract, so no change can
 * be lost in between. And its property and shape changes. */
uint32_t x_watch(uint32_t id) {
    xcb_damage_damage_t d = xcb_generate_id(c);
    xcb_damage_create(c, d, id, XCB_DAMAGE_REPORT_LEVEL_RAW_RECTANGLES);
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(c, id, XCB_CW_EVENT_MASK, &mask);
    if (shape_event) xcb_shape_select_input(c, id, 1);
    return d;
}

void x_damage_destroy(uint32_t d) { xcb_damage_destroy(c, d); }

/* The window's contents as the X server keeps them, as a pixmap; 0 if it is gone already. */
uint32_t x_name_pixmap(uint32_t w) {
    xcb_pixmap_t p = xcb_generate_id(c);
    xcb_generic_error_t *e = xcb_request_check(c, xcb_composite_name_window_pixmap_checked(c, w, p));
    if (e) {
        free(e);
        return 0;
    }
    return p;
}

void x_free_pixmap(uint32_t p) { xcb_free_pixmap(c, p); }

uint32_t x_create_gc(uint32_t d) {
    xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_create_gc(c, gc, d, 0, NULL);
    return gc;
}

void x_free_gc(uint32_t gc) { xcb_free_gc(c, gc); }

void x_copy_area(uint32_t src, uint32_t dst, uint32_t gc, int32_t x, int32_t y, int32_t w, int32_t h) {
    xcb_copy_area(c, src, dst, gc, (int16_t)x, (int16_t)y, (int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h);
}

/* Wait until the copies asked for so far are on their way to the GPU. A round trip alone is not
 * enough: the X server answers it before it hands its GPU work over, which it does only when it
 * next has nothing to do, so a copy can land after the frame that reads it. Triggering a fence
 * makes the X server hand the work over first; the GPU then finishes it before it reads the memory. */
void x_copies_done(void) {
    if (copy_fence) xcb_sync_trigger_fence(c, copy_fence);
    free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));
    if (copy_fence) xcb_sync_reset_fence(c, copy_fence);
}

void x_flush(void) { xcb_flush(c); }
bool x_error(void) { return xcb_connection_has_error(c) != 0; }
uint32_t x_overlay(void) { return overlay; }

/* Enough of DAMAGE for ccomp -l, which makes damage objects without taking anything over. */
void x_init_damage(void) { free(xcb_damage_query_version_reply(c, xcb_damage_query_version(c, 1, 1), NULL)); }

/* Become the compositor: 0, or 1 another compositor is running, 2 an extension is missing, 3 no
 * overlay window. */
int32_t x_take_over(void) {
    xcb_atom_t cm = x_intern((Bytes){(const uint8_t *)"_NET_WM_CM_S0", 13});
    xcb_get_selection_owner_reply_t *own = xcb_get_selection_owner_reply(c, xcb_get_selection_owner(c, cm), NULL);
    bool taken = own && own->owner;
    free(own);
    if (taken) return 1;
    xcb_window_t me = xcb_generate_id(c);
    xcb_create_window(c, XCB_COPY_FROM_PARENT, me, root, -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
                      XCB_COPY_FROM_PARENT, 0, NULL);
    xcb_set_selection_owner(c, me, cm, XCB_CURRENT_TIME);

    xcb_composite_query_version_reply_t *cv = xcb_composite_query_version_reply(c, xcb_composite_query_version(c, 0, 4), NULL);
    xcb_damage_query_version_reply_t *dv = xcb_damage_query_version_reply(c, xcb_damage_query_version(c, 1, 1), NULL);
    xcb_xfixes_query_version_reply_t *fv = xcb_xfixes_query_version_reply(c, xcb_xfixes_query_version(c, 5, 0), NULL);
    xcb_dri3_query_version_reply_t *d3 = xcb_dri3_query_version_reply(c, xcb_dri3_query_version(c, 1, 0), NULL);
    bool ok = cv && dv && fv && d3 && d3->major_version >= 1;
    free(cv), free(dv), free(fv), free(d3);
    if (!ok) return 2;
    xcb_sync_initialize_reply_t *sv = xcb_sync_initialize_reply(c, xcb_sync_initialize(c, 3, 1), NULL);
    if (sv && (sv->major_version > 3 || (sv->major_version == 3 && sv->minor_version >= 1))) {
        copy_fence = xcb_generate_id(c);
        xcb_sync_create_fence(c, root, copy_fence, 0);
    } else {
        fprintf(stderr, "ccomp: no SYNC fences: a changed box may now and then show what it was before\n");
    }
    free(sv);
    damage_event = xcb_get_extension_data(c, &xcb_damage_id)->first_event;
    const xcb_query_extension_reply_t *se = xcb_get_extension_data(c, &xcb_shape_id);
    if (se && se->present) shape_event = se->first_event;

    /* draw on the overlay window, which takes no input: clicks go through to the windows */
    xcb_composite_get_overlay_window_reply_t *ov = xcb_composite_get_overlay_window_reply(c, xcb_composite_get_overlay_window(c, root), NULL);
    if (!ov) return 3;
    overlay = ov->overlay_win;
    free(ov);
    xcb_xfixes_region_t empty = xcb_generate_id(c);
    xcb_xfixes_create_region(c, empty, 0, NULL);
    xcb_xfixes_set_window_shape_region(c, overlay, XCB_SHAPE_SK_INPUT, 0, 0, empty);
    xcb_xfixes_destroy_region(c, empty);
    return 0;
}

void x_grab(bool on) {
    if (on) xcb_grab_server(c);
    else xcb_ungrab_server(c);
}

void x_watch_root(void) {
    uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(c, root, XCB_CW_EVENT_MASK, &mask);
}

/* Windows drawn off screen for ccomp (on), or by the X server itself (off). */
void x_redirect(bool on) {
    if (on) xcb_composite_redirect_subwindows(c, root, XCB_COMPOSITE_REDIRECT_MANUAL);
    else xcb_composite_unredirect_subwindows(c, root, XCB_COMPOSITE_REDIRECT_MANUAL);
}

void x_show_overlay(bool on) {
    if (on) xcb_map_window(c, overlay);
    else xcb_unmap_window(c, overlay);
}

void x_release_overlay(void) { xcb_composite_release_overlay_window(c, root); }

/* The next event, decoded into e; false when none is waiting. */
bool x_poll_event(Event *e) {
    xcb_generic_event_t *ev = xcb_poll_for_event(c);
    if (!ev) return false;
    memset(e, 0, sizeof *e);
    uint8_t type = ev->response_type & 0x7f;
    if (type == damage_event + XCB_DAMAGE_NOTIFY) {
        xcb_damage_notify_event_t *d = (void *)ev;
        *e = (Event){EV_DAMAGE, d->drawable, 0, d->area.x, d->area.y, d->area.width, d->area.height, 0, 0, 0};
    } else if (shape_event && type == shape_event + XCB_SHAPE_NOTIFY) {
        xcb_shape_notify_event_t *s = (void *)ev;
        *e = (Event){.type = EV_SHAPE, .window = s->affected_window, .flag = s->shape_kind == XCB_SHAPE_SK_BOUNDING};
    } else switch (type) {
    case XCB_CREATE_NOTIFY: {
        xcb_create_notify_event_t *x = (void *)ev;
        *e = (Event){.type = EV_CREATE, .window = x->window, .other = x->parent};
        break;
    }
    case XCB_DESTROY_NOTIFY:
        *e = (Event){.type = EV_DESTROY, .window = ((xcb_destroy_notify_event_t *)ev)->window};
        break;
    case XCB_REPARENT_NOTIFY: {
        xcb_reparent_notify_event_t *x = (void *)ev;
        *e = (Event){.type = EV_REPARENT, .window = x->window, .other = x->parent};
        break;
    }
    case XCB_MAP_NOTIFY: {
        xcb_map_notify_event_t *x = (void *)ev;
        *e = (Event){.type = EV_MAP, .window = x->window, .flag = x->override_redirect};
        break;
    }
    case XCB_UNMAP_NOTIFY:
        *e = (Event){.type = EV_UNMAP, .window = ((xcb_unmap_notify_event_t *)ev)->window};
        break;
    case XCB_CONFIGURE_NOTIFY: {
        xcb_configure_notify_event_t *x = (void *)ev;
        *e = (Event){EV_CONFIGURE, x->window, x->above_sibling, x->x, x->y, x->width, x->height, x->border_width,
                     x->override_redirect, 0};
        break;
    }
    case XCB_CIRCULATE_NOTIFY: {
        xcb_circulate_notify_event_t *x = (void *)ev;
        *e = (Event){.type = EV_CIRCULATE, .window = x->window, .flag = x->place == XCB_PLACE_ON_TOP};
        break;
    }
    case XCB_PROPERTY_NOTIFY: {
        xcb_property_notify_event_t *x = (void *)ev;
        *e = (Event){.type = EV_PROPERTY, .window = x->window, .atom = x->atom};
        break;
    }
    default:
        e->type = EV_OTHER;
    }
    free(ev);
    return true;
}

/* Sleep until the X server has something to say (or a signal comes); false if the wait broke. */
bool x_wait(void) {
    struct pollfd pfd = {.fd = xcb_get_file_descriptor(c), .events = POLLIN};
    return poll(&pfd, 1, -1) >= 0 || errno == EINTR;
}

/* -------------------------------------------------------------------- the rest --- */
static volatile sig_atomic_t signals; /* 1 quit, 2 reload, 4 e-ink refresh */
static volatile sig_atomic_t last_signal; /* the signal that asked to quit, for CCOMP_DEBUG */
static void on_signal(int s) {
    signals |= s == SIGUSR1 ? 2 : s == SIGUSR2 ? 4 : 1;
    if (s != SIGUSR1 && s != SIGUSR2) last_signal = s;
}

int32_t sig_last(void) { return last_signal; }

void sig_install(void) {
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGUSR1, on_signal);
    signal(SIGUSR2, on_signal);
}

int32_t sig_take(void) {
    int32_t s = signals;
    signals = 0;
    return s;
}

double cpu_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* The file's modification time; 0 if it is not there. */
int64_t file_mtime(Bytes path) {
    char p[4096];
    if (path.len >= (int64_t)sizeof p) return 0;
    memcpy(p, path.data, (size_t)path.len), p[path.len] = 0;
    struct stat st;
    return stat(p, &st) == 0 ? (int64_t)st.st_mtime : 0;
}

/* ---------------------------------------------------------------------- Vulkan --- */
static VkInstance inst;
static VkPhysicalDevice gpu;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfamily;
static VkSurfaceKHR surface;
static VkSwapchainKHR swapchain;
static VkFormat sc_format;
static uint32_t sc_count;
static int32_t sw, sh;
static VkImage sc_images[8];
static VkImageView sc_views[8];
static VkSemaphore sc_done[8]; /* rendering finished, per swapchain image */
static int64_t sc_serial;      /* swapchains made so far: a new one shows nothing ccomp drew */
static PFN_vkWaitForPresentKHR wait_present; /* VK_KHR_present_wait; NULL without it */
static uint64_t presented; /* the last frame handed to the screen (its present id); 0 = none on this swapchain */
static VkDescriptorSetLayout set_layout;
static VkPipelineLayout pipe_layout;
static VkPipeline pipes[PIPES];
static int can_blur, queue_computes, can_eink;
static VkDescriptorSetLayout eink_set_layout;
static VkPipelineLayout eink_layout;
static VkPipeline eink_pipe;
static VkDescriptorPool pool;
static VkSampler sampler;
static VkCommandPool cmd_pool;
enum { FRAMES = 2 };
static struct {
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore acquired;
    VkSemaphore copied; /* the X server's copies into what the frame reads are done */
} frames[FRAMES];
static int frame_no;
static VkCommandBuffer cmd; /* the frame being recorded */
static VkPipeline bound;    /* the pipeline bound in it */
static PFN_vkGetMemoryFdKHR get_memory_fd;
static PFN_vkImportSemaphoreFdKHR import_semaphore_fd; /* NULL without VK_KHR_external_semaphore_fd */
static int copy_fences = -1; /* the copies the next frame must wait for, as one sync file; -1: none */

static void pick_gpu(void) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, NULL);
    if (!n) die("no Vulkan device");
    VkPhysicalDevice list[8];
    if (n > 8) n = 8;
    vkEnumeratePhysicalDevices(inst, &n, list);
    gpu = list[0];
    for (uint32_t i = 0; i < n; i++) { /* Mesa's RADV if there are two drivers for one card */
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(list[i], &p);
        if (strstr(p.deviceName, "RADV")) gpu = list[i];
    }
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &nq, qp);
    for (qfamily = 0; qfamily < nq; qfamily++) {
        VkBool32 present = 0;
        vkGetPhysicalDeviceSurfaceSupportKHR(gpu, qfamily, surface, &present);
        if ((qp[qfamily].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) break;
    }
    if (qfamily == nq) die("no queue that can draw and present");
    queue_computes = (qp[qfamily].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
}

/* SPIR-V from embed_file, which need not be 4-byte aligned: copied into words first. */
static VkShaderModule shader(Bytes code) {
    uint32_t *words = malloc((size_t)code.len);
    if (!words) die("out of memory");
    memcpy(words, code.data, (size_t)code.len);
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = (size_t)code.len, .pCode = words};
    VkShaderModule m;
    VK(vkCreateShaderModule(dev, &ci, NULL, &m));
    free(words);
    return m;
}

static void create_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps));
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[32];
    if (nf > 32) nf = 32;
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &nf, fmts);
    sc_format = fmts[0].format;
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) sc_format = fmts[i].format;
    can_blur = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    can_eink = can_blur && queue_computes && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
               (sc_format == VK_FORMAT_B8G8R8A8_UNORM || sc_format == VK_FORMAT_R8G8B8A8_UNORM);
    presented = 0; /* present ids belong to a swapchain */
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface, .minImageCount = count,
        .imageFormat = sc_format, .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
        .imageExtent = {(uint32_t)sw, (uint32_t)sh}, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (can_blur ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0) |
                      (can_eink ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0),
        .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = VK_PRESENT_MODE_FIFO_KHR, /* vsync */
        .clipped = VK_TRUE, .oldSwapchain = swapchain};
    VkSwapchainKHR old = swapchain;
    VK(vkCreateSwapchainKHR(dev, &ci, NULL, &swapchain));
    for (uint32_t i = 0; i < sc_count; i++) {
        vkDestroyImageView(dev, sc_views[i], NULL);
        vkDestroySemaphore(dev, sc_done[i], NULL);
    }
    if (old) vkDestroySwapchainKHR(dev, old, NULL);
    sc_serial++;
    sc_count = 8;
    VK(vkGetSwapchainImagesKHR(dev, swapchain, &sc_count, sc_images));
    for (uint32_t i = 0; i < sc_count; i++) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sc_format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK(vkCreateImageView(dev, &vi, NULL, &sc_views[i]));
        VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK(vkCreateSemaphore(dev, &si, NULL, &sc_done[i]));
    }
}

/* A pipeline drawing win.vert's quad with the given fragment shader, into images of `format`;
 * `blend`: premultiplied "over", else replace. */
static VkPipeline make_pipeline(VkShaderModule vs, Bytes fs_code, VkFormat format, int blend_on) {
    VkShaderModule fs = shader(fs_code);
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vin = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                            .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                 .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState blend = {
        .blendEnable = blend_on ? VK_TRUE : VK_FALSE, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xf};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = 1, .pAttachments = &blend};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                           .colorAttachmentCount = 1, .pColorAttachmentFormats = &format};
    VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo,
                                       .stageCount = 2, .pStages = stages, .pVertexInputState = &vin,
                                       .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                       .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &ds,
                                       .layout = pipe_layout};
    VkPipeline pipe;
    VK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe));
    vkDestroyShaderModule(dev, fs, NULL);
    return pipe;
}

void gpu_free(Img *g) {
    if (g->set) vkFreeDescriptorSets(dev, pool, 1, (VkDescriptorSet *)&g->set);
    if (g->view) vkDestroyImageView(dev, (VkImageView)g->view, NULL);
    if (g->image) vkDestroyImage(dev, (VkImage)g->image, NULL);
    if (g->mem) vkFreeMemory(dev, (VkDeviceMemory)g->mem, NULL);
    if (g->dmabuf > 0) close(g->dmabuf);
    memset(g, 0, sizeof *g);
}

/* A w x h image in video memory, with a view of it but no descriptor set. 0 if there is no room. */
static int make_image(Img *g, int w, int h, VkFormat format, VkImageUsageFlags usage) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
    memset(g, 0, sizeof *g);
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                             .format = format, .extent = {(uint32_t)w, (uint32_t)h, 1},
                             .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                             .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    /* a call that fails leaves its handle undefined, so each is stored only once made, and the
     * cleanup frees exactly those */
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    if (vkCreateImage(dev, &ici, NULL, &image) != VK_SUCCESS) return 0;
    g->image = (uint64_t)image;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, image, &req);
    uint32_t type = 0;
    while (type < mp.memoryTypeCount && !((req.memoryTypeBits & (1u << type)) &&
                                           (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))
        type++;
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                               .memoryTypeIndex = type};
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    int ok = type < mp.memoryTypeCount && vkAllocateMemory(dev, &ai, NULL, &mem) == VK_SUCCESS;
    if (ok) g->mem = (uint64_t)mem;
    ok = ok && vkBindImageMemory(dev, image, mem, 0) == VK_SUCCESS;
    ok = ok && vkCreateImageView(dev, &vi, NULL, &view) == VK_SUCCESS;
    if (ok) g->view = (uint64_t)view;
    if (!ok) {
        gpu_free(g);
        return 0;
    }
    g->w = w, g->h = h;
    return 1;
}

static void write_set(VkDescriptorSet set, VkImageView view, VkImageLayout layout) {
    VkDescriptorImageInfo dii = {.imageView = view, .imageLayout = layout};
    VkWriteDescriptorSet wds = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &dii};
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);
}

/* A w x h image only ccomp draws into and reads, kept in the GENERAL layout. false if there is no
 * room for it (video memory full while a game runs, or the descriptor pool): what needs it is
 * skipped, rather than ccomp quitting. */
bool gpu_make_target(Img *g, int32_t w, int32_t h) {
    if (!make_image(g, w, h, VK_FORMAT_B8G8R8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return false;
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
                                       .descriptorSetCount = 1, .pSetLayouts = &set_layout};
    if (vkAllocateDescriptorSets(dev, &dai, &set) != VK_SUCCESS) {
        gpu_free(g);
        return false;
    }
    g->set = (uint64_t)set;
    write_set(set, (VkImageView)g->view, VK_IMAGE_LAYOUT_GENERAL);
    return true;
}

/* A w x h image ccomp owns, in plain row-by-row memory, and the X pixmap of the given depth that
 * draws into the same memory: what the X server draws there, Vulkan reads without a copy. */
bool gpu_make_shared(int32_t w, int32_t h, int32_t depth, Img *g, uint32_t *pixmap) {
    *pixmap = 0;
    memset(g, 0, sizeof *g);
    VkExternalMemoryImageCreateInfo ext = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ext, .imageType = VK_IMAGE_TYPE_2D,
                             .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {(uint32_t)w, (uint32_t)h, 1}, .mipLevels = 1,
                             .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
                             .usage = VK_IMAGE_USAGE_SAMPLED_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage image;
    if (vkCreateImage(dev, &ici, NULL, &image) != VK_SUCCESS) return false;
    g->image = (uint64_t)image;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, image, &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++) /* in video memory, if it can be */
        if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = i;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
        if (req.memoryTypeBits & (1u << i)) type = i;
    /* Mesa's own flag for memory shared with the X server (what its WSI sets on swapchain images):
     * without it RADV makes the buffer explicitly synced, so the kernel files the X server's
     * copies into it as bookkeeping only, and gpu_await_copies() finds no fence to wait for. Other
     * drivers ignore it. */
    struct { VkStructureType sType; const void *pNext; bool implicit_sync; } wsi = {
        .sType = (VkStructureType)1000001003 /* VK_STRUCTURE_TYPE_WSI_MEMORY_ALLOCATE_INFO_MESA */, .implicit_sync = true};
    VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = &wsi,
                                         .image = image};
    VkExportMemoryAllocateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &ded,
                                      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &exp,
                               .allocationSize = req.size, .memoryTypeIndex = type};
    VkDeviceMemory mem;
    if (type == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &mem) != VK_SUCCESS) {
        gpu_free(g);
        return false;
    }
    g->mem = (uint64_t)mem;
    if (vkBindImageMemory(dev, image, mem, 0) != VK_SUCCESS) {
        gpu_free(g);
        return false;
    }
    VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout lay;
    vkGetImageSubresourceLayout(dev, image, &sub, &lay);
    VkMemoryGetFdInfoKHR gfi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = mem,
                                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    int fd = -1;
    if (get_memory_fd(dev, &gfi, &fd) != VK_SUCCESS || lay.offset != 0) {
        if (fd >= 0) close(fd);
        gpu_free(g);
        return false;
    }
    if (import_semaphore_fd && fd > 0) g->dmabuf = dup(fd); /* ours to keep; the X server takes fd */
    if (g->dmabuf < 0) g->dmabuf = 0;
    xcb_pixmap_t pix = xcb_generate_id(c); /* the X server takes the fd */
    xcb_generic_error_t *e = xcb_request_check(c, xcb_dri3_pixmap_from_buffer_checked(c, pix, root, (uint32_t)req.size,
        (uint16_t)w, (uint16_t)h, (uint16_t)lay.rowPitch, (uint8_t)depth, 32, fd));
    if (e) {
        free(e);
        gpu_free(g);
        return false;
    }

    /* a window without alpha has garbage there: read it as opaque */
    VkComponentMapping map = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                              depth == 32 ? VK_COMPONENT_SWIZZLE_IDENTITY : VK_COMPONENT_SWIZZLE_ONE};
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM, .components = map,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
                                       .descriptorSetCount = 1, .pSetLayouts = &set_layout};
    VkImageView view;
    VkDescriptorSet set;
    bool ok = vkCreateImageView(dev, &vi, NULL, &view) == VK_SUCCESS;
    if (ok) g->view = (uint64_t)view;
    ok = ok && vkAllocateDescriptorSets(dev, &dai, &set) == VK_SUCCESS;
    if (!ok) {
        xcb_free_pixmap(c, pix);
        gpu_free(g);
        return false;
    }
    g->set = (uint64_t)set;
    write_set(set, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g->w = w, g->h = h;
    *pixmap = pix;
    return true;
}

/* gpu_make_shared's images get the X server's copies, which the GPU runs alongside ccomp's frame,
 * and Vulkan does not wait for them on memory that is not a swapchain's. A large copy (a window
 * just opened or resized) then often lands after the frame has read the memory. So each frame
 * waits for them, through the fences the kernel keeps on the dma-buf: g's are merged into
 * copy_fences, which the next frame's submit waits on. */
void gpu_await_copies(Img *g) {
    if (!g->fresh) return;
    g->fresh = 0;
    struct dma_buf_export_sync_file ex = {.flags = DMA_BUF_SYNC_READ, .fd = -1};
    if (g->dmabuf <= 0 || ioctl(g->dmabuf, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) != 0) return;
    if (copy_fences < 0) {
        copy_fences = ex.fd;
        return;
    }
    struct sync_merge_data m = {.name = "ccomp copies", .fd2 = ex.fd};
    if (ioctl(copy_fences, SYNC_IOC_MERGE, &m) == 0) {
        close(copy_fences);
        copy_fences = m.fence;
    }
    close(ex.fd);
}

/* Vulkan on the overlay window, w x h; the six shaders' SPIR-V. */
void gpu_init(int32_t w, int32_t h, Bytes vert, Bytes frag, Bytes blur, Bytes glass, Bytes bloom, Bytes eink) {
    sw = w, sh = h;
    const char *iexts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "ccomp",
                             .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                                .enabledExtensionCount = 2, .ppEnabledExtensionNames = iexts};
    /* the loader maps in every installed driver; load only RADV (pick_gpu wants it anyway), which keeps
     * AMDVLK's ~26 MB out of memory. If RADV is not there, load them all after all. */
    int only_radv = !getenv("VK_LOADER_DRIVERS_SELECT") && !setenv("VK_LOADER_DRIVERS_SELECT", "*radeon*", 0);
    VK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t ngpu = 0;
    if (only_radv && (vkEnumeratePhysicalDevices(inst, &ngpu, NULL) != VK_SUCCESS || !ngpu)) {
        vkDestroyInstance(inst, NULL);
        unsetenv("VK_LOADER_DRIVERS_SELECT");
        VK(vkCreateInstance(&ici, NULL, &inst));
    }
    VkXcbSurfaceCreateInfoKHR sci = {.sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR, .connection = c,
                                     .window = overlay};
    VK(vkCreateXcbSurfaceKHR(inst, &sci, NULL, &surface));
    pick_gpu();

    const char *dexts[8] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
                            VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
                            VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
    uint32_t ndexts = 5;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qfamily,
                                   .queueCount = 1, .pQueuePriorities = &prio};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE};
    /* present_wait: wait for the last frame to be on screen before drawing the next. Without it, while
     * something redraws all the time, finished frames queue up for the screen (FIFO, four buffers)
     * and what it shows lags ~3 frames behind. */
    VkPhysicalDevicePresentWaitFeaturesKHR fwait = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
    VkPhysicalDevicePresentIdFeaturesKHR fid = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, .pNext = &fwait};
    uint32_t next = 0;
    vkEnumerateDeviceExtensionProperties(gpu, NULL, &next, NULL);
    VkExtensionProperties *ext = malloc(next * sizeof *ext);
    if (ext && vkEnumerateDeviceExtensionProperties(gpu, NULL, &next, ext) == VK_SUCCESS) {
        int has = 0;
        for (uint32_t i = 0; i < next; i++) {
            if (!strcmp(ext[i].extensionName, VK_KHR_PRESENT_ID_EXTENSION_NAME)) has |= 1;
            if (!strcmp(ext[i].extensionName, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) has |= 2;
            if (!strcmp(ext[i].extensionName, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) has |= 4;
        }
        if (has & 4) dexts[ndexts++] = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
        VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &fid};
        if ((has & 3) == 3) vkGetPhysicalDeviceFeatures2(gpu, &f2);
        if ((has & 3) == 3 && fid.presentId && fwait.presentWait) {
            dexts[ndexts++] = VK_KHR_PRESENT_ID_EXTENSION_NAME, dexts[ndexts++] = VK_KHR_PRESENT_WAIT_EXTENSION_NAME;
            fid.pNext = &fwait, fwait.pNext = NULL, f13.pNext = &fid;
        }
    }
    free(ext);
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = ndexts, .ppEnabledExtensionNames = dexts};
    VK(vkCreateDevice(gpu, &dci, NULL, &dev));
    if (f13.pNext) wait_present = (PFN_vkWaitForPresentKHR)vkGetDeviceProcAddr(dev, "vkWaitForPresentKHR");
    import_semaphore_fd = (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(dev, "vkImportSemaphoreFdKHR");
    vkGetDeviceQueue(dev, qfamily, 0, &queue);
    get_memory_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdKHR");
    if (!get_memory_fd) die("no vkGetMemoryFdKHR");

    create_swapchain();

    VkSamplerCreateInfo smp = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                               .minFilter = VK_FILTER_LINEAR, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VK(vkCreateSampler(dev, &smp, NULL, &sampler));
    VkDescriptorSetLayoutBinding b = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
                                      .pImmutableSamplers = &sampler};
    VkDescriptorSetLayoutCreateInfo dl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .bindingCount = 1, .pBindings = &b};
    VK(vkCreateDescriptorSetLayout(dev, &dl, NULL, &set_layout));
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1024}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4}};
    VkDescriptorPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                      .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, .maxSets = 1024,
                                      .poolSizeCount = 2, .pPoolSizes = ps};
    VK(vkCreateDescriptorPool(dev, &pci, NULL, &pool));
    VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VK(vkCreatePipelineLayout(dev, &pl, NULL, &pipe_layout));

    VkShaderModule vs = shader(vert);
    pipes[PIPE_WIN] = make_pipeline(vs, frag, sc_format, 1);
    pipes[PIPE_GLASS] = make_pipeline(vs, glass, sc_format, 1);
    pipes[PIPE_BLUR] = make_pipeline(vs, blur, VK_FORMAT_B8G8R8A8_UNORM, 0);
    pipes[PIPE_BLOOM] = make_pipeline(vs, bloom, VK_FORMAT_B8G8R8A8_UNORM, 0);
    vkDestroyShaderModule(dev, vs, NULL);

    /* e-ink: a compute shader reading the frame, keeping the panel's state and writing the result */
    VkDescriptorSetLayoutBinding eb[3] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .pImmutableSamplers = &sampler},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 2, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo edl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .bindingCount = 3, .pBindings = eb};
    VK(vkCreateDescriptorSetLayout(dev, &edl, NULL, &eink_set_layout));
    VkPushConstantRange epr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(EinkPush)};
    VkPipelineLayoutCreateInfo epl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                      .pSetLayouts = &eink_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &epr};
    VK(vkCreatePipelineLayout(dev, &epl, NULL, &eink_layout));
    VkShaderModule cs = shader(eink);
    VkComputePipelineCreateInfo ecp = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = eink_layout,
                                       .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                 .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cs, .pName = "main"}};
    VK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ecp, NULL, &eink_pipe));
    vkDestroyShaderModule(dev, cs, NULL);

    VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfamily};
    VK(vkCreateCommandPool(dev, &cpi, NULL, &cmd_pool));
    for (int i = 0; i < FRAMES; i++) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmd_pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK(vkAllocateCommandBuffers(dev, &ai, &frames[i].cmd));
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        VK(vkCreateFence(dev, &fi, NULL, &frames[i].fence));
        VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK(vkCreateSemaphore(dev, &si, NULL, &frames[i].acquired));
        VK(vkCreateSemaphore(dev, &si, NULL, &frames[i].copied));
    }
}

void gpu_info(GpuInfo *out) {
    *out = (GpuInfo){sc_format, can_blur, can_eink, sc_format == VK_FORMAT_B8G8R8A8_UNORM};
}

int64_t gpu_swapchain_serial(void) { return sc_serial; }
int32_t gpu_frames_in_flight(void) { return FRAMES; }
void gpu_idle(void) { vkDeviceWaitIdle(dev); }

/* The screen is w x h now. */
void gpu_resize(int32_t w, int32_t h) {
    sw = w, sh = h;
    vkDeviceWaitIdle(dev);
    create_swapchain();
}

/* ------------------------------------------------------------------------ frames --- */
static void barrier(VkImage img, VkImageLayout from, VkImageLayout to, uint32_t src_q, uint32_t dst_q,
                    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                    VkAccessFlags2 dst_access) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = src_stage,
                               .srcAccessMask = src_access, .dstStageMask = dst_stage, .dstAccessMask = dst_access,
                               .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = src_q,
                               .dstQueueFamilyIndex = dst_q, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                           .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cmd, &di);
}

/* The last frame on the screen: frames never queue up behind it. */
void gpu_wait_present(void) {
    if (wait_present && presented) wait_present(dev, swapchain, presented, 100 * 1000000ull);
}

/* Wait until this slot's last frame is done with its command buffer. */
void gpu_wait_slot(void) { VK(vkWaitForFences(dev, 1, &frames[frame_no].fence, VK_TRUE, UINT64_MAX)); }

/* The swapchain image to draw into; -1 if the swapchain was out of date (made again: nothing drawn). */
int32_t gpu_acquire(void) {
    uint32_t idx;
    VkResult ar = vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, frames[frame_no].acquired, VK_NULL_HANDLE, &idx);
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
        vkDeviceWaitIdle(dev);
        create_swapchain();
        return -1;
    }
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) die("cannot get a frame to draw into");
    return (int32_t)idx;
}

void gpu_record(void) {
    cmd = frames[frame_no].cmd;
    bound = VK_NULL_HANDLE;
    VK(vkResetFences(dev, 1, &frames[frame_no].fence));
    VK(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(cmd, &bi));
}

/* Imported images belong to the X server between frames: borrow them for the frame, give back after. */
void gpu_borrow(const Img *g, bool back) {
    if (!back)
        barrier((VkImage)g->image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_FOREIGN_EXT,
                qfamily, VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    else
        barrier((VkImage)g->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, qfamily,
                VK_QUEUE_FAMILY_FOREIGN_EXT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_NONE, 0);
}

/* What one of ccomp's own images holds is not needed any more; a frame still drawing with it goes first. */
void gpu_discard(const Img *g) {
    barrier((VkImage)g->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
            VK_QUEUE_FAMILY_IGNORED, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, 0,
            VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
}

/* One pass's writes before the next one's reads. */
void gpu_everything_barrier(void) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cmd, &di);
}

/* Swapchain image idx made ready to draw into: what it shows is kept, unless `all` of it is redrawn. */
void gpu_screen_ready(int32_t idx, bool all) {
    barrier(sc_images[idx], all ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
}

static void bind(VkPipeline p) {
    if (p != bound) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    bound = p;
}

static VkRect2D vk_rect(const Rect *r) { return (VkRect2D){{r->x, r->y}, {(uint32_t)r->w, (uint32_t)r->h}}; }

/* Draw into swapchain image idx, only inside box; cleared to black first if `clear`. */
void gpu_begin_screen(int32_t idx, const Rect *box, bool clear) {
    VkRect2D area = vk_rect(box);
    VkRenderingAttachmentInfo att = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = sc_views[idx],
                                     .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                     .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                                     .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = {.color = {{0, 0, 0, 1}}}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = area, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &att};
    vkCmdBeginRendering(cmd, &ri);
    bound = VK_NULL_HANDLE;
    bind(pipes[PIPE_WIN]);
    VkViewport vp = {0, 0, (float)sw, (float)sh, 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &area); /* nothing is drawn outside the box */
}

void gpu_end_rendering(void) { vkCmdEndRendering(cmd); }

void gpu_scissor(const Rect *r) {
    VkRect2D s = vk_rect(r);
    vkCmdSetScissor(cmd, 0, 1, &s);
}

void gpu_clear(const Rect *r) {
    VkClearAttachment ca = {VK_IMAGE_ASPECT_COLOR_BIT, 0, {.color = {{0, 0, 0, 1}}}};
    VkClearRect cr = {vk_rect(r), 0, 1};
    vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
}

/* One quad drawn with pipeline `pipe`, sampling g. */
void gpu_draw(int32_t pipe, const Img *g, const Push *p) {
    bind(pipes[pipe]);
    VkDescriptorSet set = (VkDescriptorSet)g->set;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof *p, p);
    vkCmdDraw(cmd, 6, 1, 0, 0);
}

/* A pass outside the screen: `area` of `to` (a target, w x h) drawn with pipeline `pipe` from `from`. */
void gpu_pass(int32_t pipe, const Img *to, const Img *from, const Rect *area, const Push *p) {
    VkRect2D a = vk_rect(area);
    VkRenderingAttachmentInfo att = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = (VkImageView)to->view,
                                     .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                     .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = a, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &att};
    vkCmdBeginRendering(cmd, &ri);
    bound = VK_NULL_HANDLE;
    VkViewport vp = {0, 0, (float)to->w, (float)to->h, 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &a);
    gpu_draw(pipe, from, p);
    vkCmdEndRendering(cmd);
}

/* (x0,y0)-(x1,y1) of what is drawn into swapchain image idx so far, at half size into the same place
 * of `half`; rendering must have ended, and the image is ready to draw into again after. */
void gpu_screen_to_half(int32_t idx, const Img *half, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    barrier(sc_images[idx], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkImageBlit blit = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .srcOffsets = {{x0, y0, 0}, {x1, y1, 1}},
                        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .dstOffsets = {{x0 / 2, y0 / 2, 0}, {x1 / 2, y1 / 2, 1}}};
    vkCmdBlitImage(cmd, sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkImage)half->image, VK_IMAGE_LAYOUT_GENERAL, 1,
                   &blit, VK_FILTER_LINEAR);
    barrier(sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
}

/* A freshly made target, before its first copy. */
void gpu_target_ready(const Img *g) {
    barrier((VkImage)g->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
            VK_QUEUE_FAMILY_IGNORED, VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT);
}

/* The same w x h box at (x, y) of one target into another. */
void gpu_copy(const Img *from, const Img *to, int32_t x, int32_t y, int32_t w, int32_t h) {
    VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffset = {x, y, 0},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffset = {x, y, 0},
                      .extent = {(uint32_t)w, (uint32_t)h, 1}};
    vkCmdCopyImage(cmd, (VkImage)from->image, VK_IMAGE_LAYOUT_GENERAL, (VkImage)to->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
}

/* ------------------------------------------------------------------------ e-ink --- */
static struct {
    Img scene; /* the frame, copied out of the swapchain */
    Img panel; /* what the panel shows, kept from frame to frame */
    Img shown; /* the frame as e-ink, copied back */
    VkDescriptorSet set;
} eink;

void gpu_eink_free(void) {
    vkDeviceWaitIdle(dev);
    if (eink.set) vkFreeDescriptorSets(dev, pool, 1, &eink.set);
    gpu_free(&eink.scene), gpu_free(&eink.panel), gpu_free(&eink.shown);
    memset(&eink, 0, sizeof eink);
}

/* Its images, for the current screen and swapchain format; false if there is no room for them. */
bool gpu_eink_make(void) {
    gpu_eink_free();
    VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
                                       .descriptorSetCount = 1, .pSetLayouts = &eink_set_layout};
    VkDescriptorSet set;
    if (!make_image(&eink.scene, sw, sh, sc_format, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) ||
        !make_image(&eink.panel, sw, sh, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT) ||
        !make_image(&eink.shown, sw, sh, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        vkAllocateDescriptorSets(dev, &dai, &set) != VK_SUCCESS) {
        gpu_eink_free();
        return false;
    }
    eink.set = set;
    VkDescriptorImageInfo dii[3] = {{.imageView = (VkImageView)eink.scene.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
                                    {.imageView = (VkImageView)eink.panel.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
                                    {.imageView = (VkImageView)eink.shown.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wds[3];
    for (int i = 0; i < 3; i++)
        wds[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = eink.set, .dstBinding = (uint32_t)i,
                                        .descriptorCount = 1, .pImageInfo = &dii[i],
                                        .descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
    vkUpdateDescriptorSets(dev, 3, wds, 0, NULL);
    return true;
}

/* The frame drawn into swapchain image idx, redrawn as e-ink: copied out, through eink.comp, and
 * copied back. `panel_fresh`: the panel holds nothing worth keeping. Leaves the image in
 * TRANSFER_DST_OPTIMAL. */
void gpu_eink_draw(int32_t idx, const EinkPush *p, bool panel_fresh) {
    VkImageCopy whole = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
    const uint32_t ig = VK_QUEUE_FAMILY_IGNORED;
    barrier(sc_images[idx], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ig, ig,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT);
    /* what scene and shown held is not needed, once the last frame is done with them */
    barrier((VkImage)eink.scene.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, ig, ig, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyImage(cmd, sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkImage)eink.scene.image, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
    barrier((VkImage)eink.scene.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, ig, ig, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    barrier((VkImage)eink.panel.image, panel_fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, ig, ig,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    barrier((VkImage)eink.shown.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, ig, ig, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, eink_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, eink_layout, 0, 1, &eink.set, 0, NULL);
    vkCmdPushConstants(cmd, eink_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof *p, p);
    vkCmdDispatch(cmd, (uint32_t)(sw + 15) / 16, (uint32_t)(sh + 15) / 16, 1);
    barrier((VkImage)eink.shown.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, ig, ig, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier(sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ig, ig,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    /* RGBA into BGRA byte for byte: the shader wrote the channels in the screen's order */
    vkCmdCopyImage(cmd, (VkImage)eink.shown.image, VK_IMAGE_LAYOUT_GENERAL, sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
}

/* The frame in swapchain image idx is recorded: hand it over (after the X server's copies) and
 * show it. `inked`: it went through e-ink. True if the swapchain was made again. */
bool gpu_submit(int32_t idx, bool inked, int64_t frame) {
    barrier(sc_images[idx], inked ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            inked ? VK_PIPELINE_STAGE_2_TRANSFER_BIT : VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            inked ? VK_ACCESS_2_TRANSFER_WRITE_BIT : VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
    VK(vkEndCommandBuffer(cmd));

    VkPipelineStageFlags wait[2] = {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
    VkSemaphore waits[2] = {frames[frame_no].acquired, frames[frame_no].copied};
    uint32_t nwait = 1;
    if (copy_fences >= 0) { /* the semaphore takes the sync file, for this one wait */
        VkImportSemaphoreFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
                                          .semaphore = frames[frame_no].copied, .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                                          .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, .fd = copy_fences};
        if (import_semaphore_fd(dev, &imp) == VK_SUCCESS) nwait = 2;
        else close(copy_fences);
        copy_fences = -1;
    }
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = nwait,
                       .pWaitSemaphores = waits, .pWaitDstStageMask = wait,
                       .commandBufferCount = 1, .pCommandBuffers = &cmd, .signalSemaphoreCount = 1,
                       .pSignalSemaphores = &sc_done[idx]};
    VK(vkQueueSubmit(queue, 1, &si, frames[frame_no].fence));
    uint32_t uidx = (uint32_t)idx;
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &sc_done[idx], .swapchainCount = 1, .pSwapchains = &swapchain,
                           .pImageIndices = &uidx};
    uint64_t id = (uint64_t)frame;
    VkPresentIdKHR ids = {.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &id};
    if (wait_present) pi.pNext = &ids;
    VkResult pr = vkQueuePresentKHR(queue, &pi);
    if (wait_present && (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR)) presented = id;
    frame_no = (frame_no + 1) % FRAMES;
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) {
        vkDeviceWaitIdle(dev);
        create_swapchain();
        return true;
    }
    return false;
}
