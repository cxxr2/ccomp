// ccomp: an X11 compositor drawn with Vulkan, written in Goose. Rounded corners, soft shadows, and
// windows not in use dimmed a little.
//
//   ccomp               run it (exits if another compositor is running)
//   pkill -USR1 ccomp   re-read the glow colour from cbar's colour file
//   ccomp -e [1|0]      e-ink on or off, or switched over without a number; works beside a running ccomp
//   pkill -USR2 ccomp   e-ink: a full refresh, which clears the ghosts
//   ccomp -l            list the windows as ccomp sees them, top first, and whether the top one would be
//                       shown directly; changes nothing, so it can run beside another compositor
//
// Every top-level window is redirected off screen (Composite). For each one, ccomp makes a Vulkan
// image in plain row-by-row memory and hands it to the X server as a pixmap (DRI3); when the window
// changes (Damage) the X server copies it there on the GPU. Then the screen is drawn again in one
// pass: the wallpaper, then each window bottom to top with a shader that rounds it, dims it and puts
// its shadow under it. Frames go out on vsync to the overlay window. Only what changed is copied and
// drawn. Stained glass blurs what is behind see-through windows; terminals can get a text gradient
// on their bold text and a CRT-like bloom; ordinary windows animate; a fullscreen window on top is
// shown directly; e-ink redraws the whole screen as electronic paper.
//
// This file holds all of that. native.c holds what Goose cannot spell (XCB replies, Vulkan's
// create infos, dma-buf ioctls, signal handlers) as plain verbs that decide nothing.
//
// Settings are compiled in: edit config.goose and run make.

import std;
import os;
import math;
import config;

// ----------------------------------------------------------------- the native layer ---
// Vulkan handles are u64s; every struct here is laid out field for field as native.c's.
struct Img { image: u64, mem: u64, view: u64, set: u64, w: i32, h: i32, dmabuf: i32, fresh: i32 }
struct Rect { x: i32, y: i32, w: i32, h: i32 }
struct Geom { x: i32, y: i32, w: i32, h: i32, bw: i32, depth: i32, mapped: i32, override: i32, input_only: i32 }
struct Event { kind: i32, window: u32, other: u32, x: i32, y: i32, w: i32, h: i32, bw: i32, flag: i32, atom: u32 }
struct Screen { root: u32, w: i32, h: i32 }
struct GpuInfo { format: i32, can_blur: i32, can_eink: i32, bgra: i32 }
// win.vert's and the fragment shaders' push constants
struct Push {
    rect: f32[4], screen: f32[2], radius: f32, dim: f32, shadow: f32, sigma: f32, shadow_off: f32[2],
    opacity: f32, margin: f32, border: f32, pad_: f32, shadow_color: f32[4],
    uv: f32[4],                 // the part of the image drawn in rect
    marker: f32[4], grad: f32[4], // bold text's gradient: its colour and on; line height, first line, top, bottom
    bold_colors: u32[8],        // and the terminal's bright colours, which coloured bold text is drawn in (0xRRGGBB)
    bloom: f32[4],              // text's glow: strength, radius, threshold; w: 1 = the image drawn is the glow
    border_grad: f32[8]         // the border's gradient: from (w: on), to (w: angle)
}
// eink.comp's
struct EinkPush {
    paper: f32[4], ink: f32[4], // colours; the paper's grain, how much colour shows
    tone: f32[4],               // contrast, gamma, grey levels, ghost strength
    step: f32[4],               // how far pixels and ghosts move this frame, refresh flash, invert
    size: i32[2], swap: i32, fresh: i32
}

let EV_DAMAGE = 1;
let EV_SHAPE = 2;
let EV_CREATE = 3;
let EV_DESTROY = 4;
let EV_REPARENT = 5;
let EV_MAP = 6;
let EV_UNMAP = 7;
let EV_CONFIGURE = 8;
let EV_CIRCULATE = 9;
let EV_PROPERTY = 10;
let PIPE_WIN = 0;
let PIPE_GLASS = 1;
let PIPE_BLUR = 2;
let PIPE_BLOOM = 3;

extern fn x_connect(s: Screen&) -> bool;
extern fn x_intern(name: const u8[:]) -> u32;
extern fn x_prop32(w: u32, prop: u32) -> u32;
extern fn x_set_prop32(w: u32, prop: u32, v: u32);
extern fn x_has_prop(w: u32, prop: u32) -> bool;
extern fn x_wm_class(w: u32, out: u8[>..]&);
extern fn x_children(w: u32, out: u32[:]) -> i64;
extern fn x_window(id: u32, out: Geom&) -> bool;
extern fn x_geometry(d: u32, out: Geom&) -> bool;
extern fn x_shape_rects(w: u32, out: Rect[:]) -> i64;
extern fn x_watch(id: u32) -> u32;
extern fn x_damage_destroy(d: u32);
extern fn x_name_pixmap(w: u32) -> u32;
extern fn x_free_pixmap(p: u32);
extern fn x_create_gc(d: u32) -> u32;
extern fn x_free_gc(gc: u32);
extern fn x_copy_area(src: u32, dst: u32, gc: u32, x: i32, y: i32, w: i32, h: i32);
extern fn x_copies_done();
extern fn x_flush();
extern fn x_error() -> bool;
extern fn x_overlay() -> u32;
extern fn x_init_damage();
extern fn x_take_over() -> i32;
extern fn x_grab(on: bool);
extern fn x_watch_root();
extern fn x_redirect(on: bool);
extern fn x_show_overlay(on: bool);
extern fn x_release_overlay();
extern fn x_poll_event(e: Event&) -> bool;
extern fn x_wait() -> bool;
extern fn sig_install();
extern fn sig_take() -> i32;
extern fn sig_last() -> i32;
extern fn cpu_now() -> f64;
extern fn file_mtime(path: const u8[:]) -> i64;
extern fn gpu_init(w: i32, h: i32, vert: const u8[:], frag: const u8[:], blur: const u8[:], glass: const u8[:],
                   bloom: const u8[:], eink: const u8[:]);
extern fn gpu_info(out: GpuInfo&);
extern fn gpu_swapchain_serial() -> i64;
extern fn gpu_idle();
extern fn gpu_resize(w: i32, h: i32);
extern fn gpu_free(g: Img&);
extern fn gpu_make_target(g: Img&, w: i32, h: i32) -> bool;
extern fn gpu_make_shared(w: i32, h: i32, depth: i32, g: Img&, pixmap: u32&) -> bool;
extern fn gpu_await_copies(g: Img&);
extern fn gpu_wait_present();
extern fn gpu_wait_slot();
extern fn gpu_acquire() -> i32;
extern fn gpu_record();
extern fn gpu_borrow(g: const Img&, back: bool);
extern fn gpu_discard(g: const Img&);
extern fn gpu_everything_barrier();
extern fn gpu_screen_ready(idx: i32, all: bool);
extern fn gpu_begin_screen(idx: i32, box: const Rect&, clear: bool);
extern fn gpu_end_rendering();
extern fn gpu_scissor(r: const Rect&);
extern fn gpu_clear(r: const Rect&);
extern fn gpu_draw(pipe: i32, g: const Img&, p: const Push&);
extern fn gpu_pass(pipe: i32, to: const Img&, from: const Img&, area: const Rect&, p: const Push&);
extern fn gpu_screen_to_half(idx: i32, half: const Img&, x0: i32, y0: i32, x1: i32, y1: i32);
extern fn gpu_target_ready(g: const Img&);
extern fn gpu_copy(from: const Img&, to: const Img&, x: i32, y: i32, w: i32, h: i32);
extern fn gpu_eink_free();
extern fn gpu_eink_make() -> bool;
extern fn gpu_eink_draw(idx: i32, p: const EinkPush&, panel_fresh: bool);
extern fn gpu_submit(idx: i32, inked: bool, frame: i64) -> bool;

// the shaders, compiled to SPIR-V by make and built into the program
let SPV_VERT = embed_file("../shaders/win.vert.spv");
let SPV_FRAG = embed_file("../shaders/win.frag.spv");
let SPV_BLUR = embed_file("../shaders/blur.frag.spv");
let SPV_GLASS = embed_file("../shaders/glass.frag.spv");
let SPV_BLOOM = embed_file("../shaders/bloom.frag.spv");
let SPV_EINK = embed_file("../shaders/eink.comp.spv");

fn die(msg: const u8[:]) {
    write_stderr(str("ccomp: ", msg, "\n"));
    exit(1);
}

fn warn(msg: const u8[:]) { write_stderr(str("ccomp: ", msg, "\n")); }

fn debug() -> bool {
    var v: u8[>..] = [];
    return env("CCOMP_DEBUG", v);
}

fn now() -> f64 { clock() }

// ---------------------------------------------------------------------------- X ---
var root: u32 = 0;
var overlay: u32 = 0;
var sw: i32 = 0;    // screen size
var sh: i32 = 0;

let A_ACTIVE = 0;
let A_TYPE = 1;
let A_WM_STATE = 2;
let A_ROOTPMAP = 3;
let A_ESETROOT = 4;
let T_DOCK = 5;
let T_DESKTOP = 6;
let T_MENU = 7;
let T_POPUP = 8;
let T_DROPDOWN = 9;
let T_TOOLTIP = 10;
let T_NOTIFICATION = 11;
let T_DND = 12;
let T_COMBO = 13;
let A_EINK = 14;
let atom_names = ["_NET_ACTIVE_WINDOW", "_NET_WM_WINDOW_TYPE", "WM_STATE", "_XROOTPMAP_ID", "ESETROOT_PMAP_ID",
                  "_NET_WM_WINDOW_TYPE_DOCK", "_NET_WM_WINDOW_TYPE_DESKTOP", "_NET_WM_WINDOW_TYPE_MENU",
                  "_NET_WM_WINDOW_TYPE_POPUP_MENU", "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", "_NET_WM_WINDOW_TYPE_TOOLTIP",
                  "_NET_WM_WINDOW_TYPE_NOTIFICATION", "_NET_WM_WINDOW_TYPE_DND", "_NET_WM_WINDOW_TYPE_COMBO", "_CCOMP_EINK"];
var atoms: u32[atom_names.len];
let ATOM_WM_CLASS: u32 = 67;    // predefined

// The value of the leading hex digits of s, as strtoul reads them.
fn hex_prefix(s: const u8[:]) -> u32 {
    var v: u32 = 0;
    for c in s {
        let d: u32 = if c >= '0' && c <= '9' { c - '0' } else if c >= 'a' && c <= 'f' { c - 'a' + 10 }
                     else if c >= 'A' && c <= 'F' { c - 'A' + 10 } else { break; };
        v = v * 16 + d;
    }
    return v;
}

fn is_hex(c: u8) -> bool { (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == '#' }

// One colour from a polybar-style colour file ("name = [#][aa]rrggbb"), or fallback.
fn file_color(name: const u8[:], fallback: u32) -> u32 {
    var rgb = fallback;
    guard name.len > 0 && colorfile.len > 0 else { return rgb; }
    var path: u8[>..] = [];
    if colorfile[0] == '~' {
        env("HOME", path);
        path.append(colorfile[1..]);
    } else {
        path.append(colorfile);
    }
    var text: u8[>..] = [];
    guard read_file(path, text) else { return rgb; }
    each_split(text, '\n') {
        let line = trim_start(it);
        var k = 0;
        while k < line.len && ((line[k] >= 'a' && line[k] <= 'z') || line[k] == '-') { k++; }
        guard k > 0;
        let rest = trim_start(line[k..]);
        guard rest.len > 0 && rest[0] == '=';
        let v = trim_start(rest[1..]);
        guard v.len > 0 && is_hex(v[0]);
        if line[..k] == name {
            rgb = hex_prefix(if v[0] == '#' { v[1..] } else { v }) & 0xffffff;
        }
    };
    return rgb;
}

fn channel(rgb: u32, shift: i64) -> f32 {
    let v: f32 = (rgb >> shift) & 255;
    return v / 255;
}

// The focused window's border: from, to (rgb), on, and the angle in radians in to's w.
var border_grad: f32[8];
// The glow's colour, from the colour file so it matches the bar; lifted so it shows as light on a
// dark desktop. Without the file, shadow_color.
var glow: f32[3];

fn load_colors() {
    let rgb = file_color(glow_key, shadow_color);
    let base = file_color(border_color, border_fallback);
    for i in 3 { // lighter at the start, darker at the end, as cbar shades its letters
        let ch = channel(base, 16 - 8 * i);
        border_grad[i] = ch + (1 - ch) * border_light / 100.0;
        border_grad[4 + i] = ch * (1 - border_dark / 100.0);
    }
    border_grad[7] = border_angle * 3.14159265 / 180;
    let ch: f32[3] = [channel(rgb, 16), channel(rgb, 8), channel(rgb, 0)];
    let top = max(ch[0], max(ch[1], ch[2]));
    let k: f32 = if glow_brightness > 0 && top > 0 { glow_brightness / top } else { 1 }; // same hue, lit up
    for i in 3 { glow[i] = min(ch[i] * k, 1.0); }
}

// ---------------------------------------------------------------- GPU bookkeeping ---
fn info() -> GpuInfo {
    var g = default<GpuInfo>();
    gpu_info(g);
    return g;
}
fn can_blur() -> bool { info().can_blur != 0 }  // the swapchain can be read back, so stained glass works
fn can_eink() -> bool { info().can_eink != 0 }  // and written by copies, in 8-bit RGBA or BGRA

let FRAMES = 2;          // frames in flight: native.c's
let MAX_LEVELS = 5;
var level: Img[MAX_LEVELS]; // the blur's working images: level k is the screen at 1/2^k size

// The blur's working images, for the current screen size. If one can't be made, stained glass is
// off (blur_behind checks) until the screen next changes size.
fn make_levels() {
    for k in 1..MAX_LEVELS {
        if level[k].image != 0 { gpu_free(level[k]); }
        if !gpu_make_target(level[k], max(sw >> k, 1), max(sh >> k, 1)) {
            warn("no room for the glass blur's images; stained glass is off");
        }
    }
}

// Images given up while the GPU may still be drawing from them, freed once it cannot be.
struct Trashed { g: Img, frame: i64 }  // frame: the last frame that may use it
var trash: Trashed[>..<];
var frames_drawn: i64 = 0;   // frames handed to the GPU so far

fn trash_image(g: Img&) {
    trash.push(Trashed { g: g, frame: frames_drawn });
    g = default<Img>();
}

// Free what no frame up to `done` can still be using.
fn empty_trash(done: i64) {
    var i = trash.len - 1;
    while i >= 0 {
        if trash[i].frame <= done {
            gpu_free(trash[i].g);
            swap_remove(trash, i);
        }
        i -= 1;
    }
}

// ---------------------------------------------------------------------- regions ---
// Parts of the screen, as a few boxes. One box round all of them would mostly be the whole screen:
// what changes is often small and far apart, like the wallpaper's packets.
struct Box { x0: i32, y0: i32, x1: i32, y1: i32 }
let MAX_BOXES = 8;
struct Region { boxes: Box[..MAX_BOXES] }

fn area(b: Box) -> i64 { (b.x1 - b.x0) as i64 * (b.y1 - b.y0) }
fn union(a: Box, b: Box) -> Box { Box { min(a.x0, b.x0), min(a.y0, b.y0), max(a.x1, b.x1), max(a.y1, b.y1) } }
fn empty(b: Box) -> bool { b.x1 <= b.x0 || b.y1 <= b.y0 }

// Add a box. It joins one it overlaps or nearly touches when that wastes little, and when there
// are too many, the one it wastes least joining.
fn region_add(g: Region&, x0: i32, y0: i32, x1: i32, y1: i32) {
    var a = Box { x0, y0, x1, y1 };
    guard !empty(a) else { return; }
    loop {
        var best = -1;
        var least: i64 = 0;
        for b, i in g.boxes {
            let o = Box { max(a.x0, b.x0), max(a.y0, b.y0), min(a.x1, b.x1), min(a.y1, b.y1) };
            let overlap = if empty(o) { 0 } else { area(o) };
            let waste = area(union(a, b)) - (area(a) + area(b) - overlap); // drawn though not changed
            if best < 0 || waste < least {
                best = i;
                least = waste;
            }
        }
        if best < 0 || (least > 64 * 64 && g.boxes.len < MAX_BOXES) { break; }
        a = union(a, g.boxes[best]); // join them, and see whether the bigger box now joins another
        swap_remove(g.boxes, best);
    }
    g.boxes.push(a);
}

// Only what is on the screen counts.
fn region_clip(g: Region&) {
    var i = g.boxes.len - 1;
    while i >= 0 {
        let b = g.boxes[i];
        let c = Box { max(b.x0, 0), max(b.y0, 0), min(b.x1, sw), min(b.y1, sh) };
        if empty(c) { swap_remove(g.boxes, i); } else { g.boxes[i] = c; }
        i -= 1;
    }
}

// What the next frame must redraw: everything, or those parts of the screen.
var redraw_all = true;
var pending: Region;
var dirty = true;
fn redraw_box(x0: i32, y0: i32, x1: i32, y1: i32) { region_add(pending, x0, y0, x1, y1); }
fn changed_all() {
    dirty = true;
    redraw_all = true;
}

// ---------------------------------------------------------------------- windows ---
let K_NORMAL = 0;
let K_POPUP = 1;
let K_FLAT = 2;
let K_NOSHADOW = 3;
let AN_NONE = 0;
let AN_OPEN = 1;
let AN_CLOSE = 2;
let AN_SHOW = 3;
let AN_HIDE = 4;
let AN_MOVE = 5;
let MAX_PIECES = 16;

struct Win {
    id: u32, client: u32,
    x: i32, y: i32, w: i32, h: i32, bw: i32, depth: i32,
    mapped: bool, override: bool, kind: i32,
    ghost: bool,          // InputOnly: never drawn, kept only so restacking above it lands in the right place
    glass: bool,          // stained glass behind it
    bold_gradient: bool,  // a terminal whose bold text gets the gradient
    damage: u32,
    src: u32,             // the window's contents, as the X server keeps them
    copy: u32,            // our copy of them, which the GPU reads
    gc: u32,
    img: Img,
    glow: Img[2],         // a terminal's glow at half size, and the blur's other half; made in make_glow
    glow_dirty: bool,     // what it shows changed since its glow was made
    blur: Img,            // glass: the blur of what is under it, kept while that stays the same (level 1's size)
    blur_stale: Box,      // where on the screen what is under it changed since; none if empty
    stale: bool,          // needs its pixmaps made and imported again
    changed: bool,        // drawn into since the last copy
    cbox: Box,            // where, in the window: the box to copy
    ever_mapped: bool,    // shown before: mapping it again is a workspace switch, not an opening
    dead: bool,           // destroyed, kept only to finish closing
    anim: i32,            // AN_*
    anim_start: f64,
    from_opacity: f32,    // closing or hiding: where the fade starts
    from: f32[4],         // moving: the rectangle it slides from
    npieces: i32,         // shaped (SHAPE extension): its separate parts, drawn each on its own; 0 = all of it, -1 none
    piece: Rect[MAX_PIECES] // each part, in the window with its border
}

var wins: Win[>..<];      // bottom to top
var active: u32 = 0;      // the client window with focus
var wallpaper: Img;
var wallpaper_pixmap: u32 = 0; // the root's
var wallpaper_copy: u32 = 0;   // and ours
var unredirected = false; // a fullscreen window is shown directly

fn frame_w(w: const Win&) -> i32 { w.w + 2 * w.bw }
fn frame_h(w: const Win&) -> i32 { w.h + 2 * w.bw }

fn find_win(id: u32) -> i64 {
    for w, i in wins { if w.id == id && !w.dead { return i; } }
    return -1;
}

// The window inside a frame that has WM_STATE: the application's own.
recursive fn client_of(w: u32, depth: i64) -> u32 {
    if x_has_prop(w, atoms[A_WM_STATE]) { return w; }
    if depth > 2 { return 0; }
    var kids: u32[256] = [0; 256];
    var i = min(x_children(w, kids), kids.len) - 1;
    while i >= 0 {
        let found = client_of(kids[i], depth + 1);
        if found != 0 { return found; }
        i -= 1;
    }
    return 0;
}

// WM_CLASS (instance\0class\0) has one of these names.
fn class_in(w: u32, classes) -> bool {
    var cls: u8[>..] = [];
    x_wm_class(w, cls);
    var found = false;
    each_split(cls, 0) {
        for c in classes { if it.len > 0 && it == c { found = true; } }
    };
    return found;
}

fn classify(w: Win&) {
    w.client = client_of(w.id, 0);
    let who = if w.client != 0 { w.client } else { w.id };
    let t = x_prop32(who, atoms[A_TYPE]);
    w.glass = w.depth == 32 && class_in(who, glass_classes); // only see-through windows: their frame has alpha
    w.bold_gradient = class_in(who, gradient_classes);
    if w.bold_gradient { read_palette(); } // a new terminal: the theme may have changed
    if t == atoms[T_DOCK] || t == atoms[T_DESKTOP] || class_in(who, flat_classes) {
        w.kind = K_FLAT;
    } else if t == atoms[T_DND] {
        w.kind = K_NOSHADOW;
    } else if t == atoms[T_MENU] || t == atoms[T_POPUP] || t == atoms[T_DROPDOWN] || t == atoms[T_TOOLTIP] ||
              t == atoms[T_NOTIFICATION] || t == atoms[T_COMBO] || (w.override && w.client == 0) {
        w.kind = K_POPUP; // i3's frames are override-redirect too, but hold an application
    } else {
        w.kind = K_NORMAL;
    }
}

// Read the window's bounding shape and split it into the parts that do not touch each other, as the
// cards of ccard: the gaps between them stay see-through instead of being drawn as black.
var shape_buf: Rect[4096];
fn read_shape(w: Win&) {
    w.npieces = 0;
    let n = x_shape_rects(w.id, shape_buf);
    guard n >= 0 && n <= shape_buf.len else { return; } // no SHAPE, or too many to read: draw it whole
    let fw = frame_w(w);
    let fh = frame_h(w);
    let r0 = shape_buf[0];
    guard !(n == 1 && r0.x <= -w.bw && r0.y <= -w.bw && r0.x + r0.w >= fw - w.bw && r0.y + r0.h >= fh - w.bw) else {
        return;
    }
    var pc: Box[..MAX_PIECES] = []; // as x0, y0, x1, y1 while they grow
    for r in shape_buf[..n] {
        let b = Box { r.x + w.bw, r.y + w.bw, r.x + w.bw + r.w, r.y + w.bw + r.h };
        guard !empty(b);
        var k = 0;
        while k < pc.len && !(b.x0 <= pc[k].x1 && b.x1 >= pc[k].x0 && b.y0 <= pc[k].y1 && b.y1 >= pc[k].y0) { k++; }
        if k < pc.len {
            pc[k] = union(pc[k], b);
        } else if pc.len < MAX_PIECES {
            pc.push(b);
        } else {
            return; // too many: draw it whole
        }
    }
    for b, k in pc { w.piece[k] = Rect { b.x0, b.y0, b.x1 - b.x0, b.y1 - b.y0 }; }
    w.npieces = if pc.len > 0 { pc.len as i32 } else { -1 }; // -1: shaped to nothing
}

fn drop_image(w: Win&) {
    if w.img.image != 0 { trash_image(w.img); } // it may be in a frame still being drawn
    for k in 2 { if w.glow[k].image != 0 { trash_image(w.glow[k]); } }
    if w.blur.image != 0 { trash_image(w.blur); }
    if w.src != 0 { x_free_pixmap(w.src); }
    if w.copy != 0 { x_free_pixmap(w.copy); }
    if w.gc != 0 { x_free_gc(w.gc); }
    w.src = 0;
    w.copy = 0;
    w.gc = 0;
}

fn add_win(id: u32, at: i64) {
    if id == overlay || find_win(id) >= 0 { return; }
    var g = default<Geom>();
    guard x_window(id, g) else { return; }
    var w = Win { id: id, x: g.x, y: g.y, w: g.w, h: g.h, bw: g.bw, depth: g.depth, mapped: g.mapped != 0,
                  override: g.override != 0, stale: true, .. };
    w.ever_mapped = w.mapped;
    if g.input_only != 0 { // nothing to draw; X still stacks others relative to it
        w.ghost = true;
        w.stale = false;
    } else {
        w.damage = x_watch(id);
        if w.mapped {
            classify(w);
            read_shape(w);
        }
    }
    insert_at(wins, if at < 0 || at > wins.len { wins.len } else { at }, w);
}

fn remove_win_at(i: i64, destroyed: bool) {
    drop_image(wins[i]);
    if !destroyed && wins[i].damage != 0 { x_damage_destroy(wins[i].damage); } // a destroyed window takes its damage with it
    remove_at(wins, i);
    changed_all();
}

fn remove_win(id: u32, destroyed: bool) {
    let i = find_win(id);
    if i >= 0 { remove_win_at(i, destroyed); }
}

fn restack(id: u32, above: u32) { // put id just over `above` (or at the bottom)
    let i = find_win(id);
    guard i >= 0 else { return; }
    let keep = remove_at(wins, i);
    var at: i64 = 0;
    if above != 0 {
        let s = find_win(above);
        at = if s >= 0 { s + 1 } else { wins.len };
    }
    insert_at(wins, at, keep);
}

fn copy_contents(w: Win&) {
    let c = Box { max(w.cbox.x0, 0), max(w.cbox.y0, 0), min(w.cbox.x1, frame_w(w)), min(w.cbox.y1, frame_h(w)) };
    if !empty(c) { x_copy_area(w.src, w.copy, w.gc, c.x0, c.y0, c.x1 - c.x0, c.y1 - c.y0); }
    w.changed = false;
    w.glow_dirty = true;
    w.img.fresh = 1;
    w.cbox = Box { 0, 0, 0, 0 };
}

fn ensure_image(w: Win&) {
    if !w.stale || !w.mapped || w.ghost { return; }
    drop_image(w);
    w.stale = false;
    let fw = frame_w(w);
    let fh = frame_h(w);
    if fw <= 0 || fh <= 0 { return; }
    w.src = x_name_pixmap(w.id);
    guard w.src != 0 else { return; } // gone already
    var copy: u32 = 0;
    if !gpu_make_shared(fw, fh, w.depth, w.img, copy) {
        drop_image(w);
        return;
    }
    w.copy = copy;
    w.gc = x_create_gc(w.copy);
    w.cbox = Box { 0, 0, fw, fh }; // all of it, the first time
    copy_contents(w);
    redraw_all = true;
}

fn load_wallpaper() {
    var p = x_prop32(root, atoms[A_ROOTPMAP]);
    if p == 0 { p = x_prop32(root, atoms[A_ESETROOT]); }
    if p == wallpaper_pixmap && wallpaper.image != 0 { return; }
    if wallpaper.image != 0 {
        trash_image(wallpaper);
        x_free_pixmap(wallpaper_copy);
    }
    wallpaper_pixmap = p;
    var g = default<Geom>();
    var copy: u32 = 0;
    if x_geometry(p, g) && gpu_make_shared(g.w, g.h, g.depth, wallpaper, copy) {
        wallpaper_copy = copy;
        let gc = x_create_gc(copy);
        x_copy_area(p, copy, gc, 0, 0, g.w, g.h);
        x_free_gc(gc);
        x_copies_done();
        wallpaper.fresh = 1;
    }
    changed_all();
}

// ------------------------------------------------------------------- placement ---
fn fullscreen(w: const Win&) -> bool { w.x <= 0 && w.y <= 0 && w.x + w.w >= sw && w.y + w.h >= sh }

fn visible(w: const Win&) -> bool {
    let shown = w.mapped || w.anim == AN_HIDE || w.anim == AN_CLOSE; // fading out is still on screen
    return shown && w.img.set != 0 && w.x < sw && w.y < sh && w.x + frame_w(w) > 0 && w.y + frame_h(w) > 0;
}

fn anim_time(anim: i32) -> f32 {
    if anim == AN_OPEN { open_time } else if anim == AN_CLOSE { close_time } else if anim == AN_SHOW { show_time }
    else if anim == AN_HIDE { hide_time } else if anim == AN_MOVE { move_time } else { 0 }
}

// Where window w is drawn now and how opaque: its own rectangle, or partway through an animation.
fn placement(w: const Win&, t_now: f64) -> f32[4], f32 {
    var rect = f4(w.x, w.y, frame_w(w), frame_h(w));
    var opacity: f32 = 1;
    let dur = anim_time(w.anim);
    if w.anim == AN_NONE || dur <= 0 { return rect, opacity; }
    let t = clamp(((t_now - w.anim_start) / dur) as f32, 0.0, 1.0);
    let e = 1 - (1 - t) * (1 - t) * (1 - t); // eases out
    var scale: f32 = 1;
    if w.anim == AN_OPEN {
        scale = open_scale + (1 - open_scale) * e;
        opacity = e;
    } else if w.anim == AN_CLOSE {
        scale = 1 - (1 - open_scale) * e;
        opacity = w.from_opacity * (1 - e);
    } else if w.anim == AN_SHOW {
        opacity = e;
    } else if w.anim == AN_HIDE {
        opacity = w.from_opacity * (1 - e);
    } else if w.anim == AN_MOVE {
        for k in 4 { rect[k] = w.from[k] + (rect[k] - w.from[k]) * e; }
    }
    if scale != 1 { // about the centre
        rect[0] += rect[2] * (1 - scale) / 2;
        rect[1] += rect[3] * (1 - scale) / 2;
        rect[2] *= scale;
        rect[3] *= scale;
    }
    return rect, opacity;
}

fn start_anim(w: Win&, anim: i32) {
    let rect, op = placement(w, now());
    if anim == AN_MOVE { w.from = rect; }
    w.from_opacity = op;
    w.anim = if w.kind == K_NORMAL && !unredirected && anim_time(anim) > 0 { anim } else { AN_NONE };
    w.anim_start = now();
    changed_all();
}

// Set while a window of gradient_classes is drawn: its bold text (drawn in bold_color) gets the
// text gradient, lighter at the top of each line and darker at the bottom; bloom while its glow is.
var bold_marker: f32[4];
var bold_grad: f32[4];
var bloom: f32[4];
var bold_colors: u32[8] = [0xffffffff; 8]; // ~0: none
var palette_seen: i64 = 0;

// The bright colours from gradient_palette (Alacritty's [colors.bright]): coloured bold text is drawn
// in them. One equal to the text colour or to a normal colour is left out, as plain text uses it
// too, and so is bright black: programs use it as plain grey for borders and dim text (yazi's
// "darkgray"), where a gradient breaks box-drawing lines up cell by cell. Read again when the
// file has changed.
fn read_palette() {
    guard gradient_palette.len > 0 else { return; }
    var path: u8[>..] = [];
    if gradient_palette[0] == '~' {
        env("HOME", path);
        path.append(gradient_palette[1..]);
    } else {
        path.append(gradient_palette);
    }
    let mtime = file_mtime(path);
    guard mtime != 0 && mtime != palette_seen else { return; }
    palette_seen = mtime;
    var text: u8[>..] = [];
    guard read_file(path, text) else { return; }
    var bright: u32[..16] = [];
    var plain: u32[..24] = [];
    var section: u8[..64] = [];
    each_split(text, '\n') {
        let line = it;
        guard line.len > 0;
        if line[0] == '[' {
            var end = 1;
            while end < line.len && line[end] != ']' && end < 64 { end++; }
            if end > 1 {
                section.clear();
                section.append(line[1..end]);
            }
        } else {
            let hash = find(line, "#");
            guard hash >= 0 && find(line, "=") >= 0;
            let col = hex_prefix(line[hash + 1..]);
            if section == "colors.bright" {
                if bright.len < bright.cap && find(line, "black") < 0 { bright.push(col); }
            } else if (section == "colors.normal" || (section == "colors.primary" && find(line, "foreground") >= 0)) &&
                      plain.len < plain.cap {
                plain.push(col);
            }
        }
    };
    var n = 0;
    for b in bright {
        guard n < 8 && !contains(plain, b);
        bold_colors[n] = b;
        n++;
    }
    while n < 8 {
        bold_colors[n] = 0xffffffff;
        n++;
    }
}

// Floats from whatever numbers: array literals take their elements' own type.
fn f2(a: f32, b: f32) -> f32[2] { [a, b] }
fn f4(a: f32, b: f32, c: f32, d: f32) -> f32[4] { [a, b, c, d] }

let FULL_UV: f32[4] = [0.0, 0.0, 1.0, 1.0];

fn draw_quad(g: const Img&, rect: f32[4], r: f32, dim: f32, shadow: f32, opacity: f32, uv: f32[4], border: f32) {
    let margin: f32 = if shadow > 0 { abs(3 * shadow_sigma + max(shadow_dx, shadow_dy) + 2) } else { 1 };
    let p = Push { rect: rect, screen: f2(sw, sh), radius: r, dim: dim, shadow: shadow, sigma: shadow_sigma,
                   shadow_off: [shadow_dx, shadow_dy], opacity: opacity, margin: margin, border: border, pad_: 0,
                   shadow_color: [glow[0], glow[1], glow[2], 1], uv: uv, marker: bold_marker, grad: bold_grad,
                   bold_colors: bold_colors, bloom: bloom, border_grad: border_grad };
    gpu_draw(PIPE_WIN, g, p);
}

// ------------------------------------------------------------------ stained glass ---
let GLASS_MARGIN = 48; // how far past a glass window the blur reads
// Blurring again only around a change: the passes spread it ~50 px (more than GLASS_MARGIN once
// the smaller levels round their edges), so what is kept is twice that around it, and what is read
// twice that again, the blur being wrong near the edges of what it read.
let STALE_SPREAD = 2 * GLASS_MARGIN;
let STALE_READ = 4 * GLASS_MARGIN + 16;

// Blur what is on the screen so far around (x0,y0)-(x1,y1) into level 1 and keep `part` of it (on
// the screen; all of it without has_part) in `keep`, made the size of level 1 if it is not. The blur
// near the edges of what it read is not right, so `part` must stay GLASS_MARGIN inside them. Then go
// on drawing the screen.
fn blur_behind(idx: i32, box: Rect, x0_: i32, y0_: i32, x1_: i32, y1_: i32, keep: Img&, part: Box, has_part: bool) {
    let levels = clamp(glass_levels, 1, MAX_LEVELS - 1);
    let x0 = if x0_ < 0 { 0 } else { x0_ & ~15 }; // on whole pixels of every level
    let y0 = if y0_ < 0 { 0 } else { y0_ & ~15 };
    let x1 = min(x1_, sw);
    let y1 = min(y1_, sh);
    if x1 - x0 < 32 || y1 - y0 < 32 { return; }
    for k in 1..levels + 1 { if level[k].set == 0 { return; } } // make_levels found no room: no glass
    gpu_end_rendering();
    for k in 1..levels + 1 { gpu_discard(level[k]); } // what they held is not needed
    gpu_screen_to_half(idx, level[1], x0, y0, x1, y1);

    // down to the smallest level and back up, each pass spreading it a little
    for step in 0..2 * (levels - 1) {
        let down = step < levels - 1;
        let from = if down { 1 + step } else { levels - (step - (levels - 1)) };
        let to = if down { from + 1 } else { from - 1 };
        gpu_everything_barrier();
        let a = Rect { x0 >> to, y0 >> to, (x1 - x0) >> to, (y1 - y0) >> to };
        let p = Push { rect: f4(a.x, a.y, a.w, a.h), screen: f2(level[to].w, level[to].h), radius: glass_spread,
                       dim: if down { 0 } else { 1 }, shadow_off: f2(1.0 / level[from].w, 1.0 / level[from].h),
                       opacity: if down { 2 } else { 0.5 }, .. };
        gpu_pass(PIPE_BLUR, level[to], level[from], a, p);
    }
    gpu_everything_barrier();
    if keep.w != level[1].w || keep.h != level[1].h {
        if keep.image != 0 { trash_image(keep); }
        if !gpu_make_target(keep, level[1].w, level[1].h) { // no glass this frame; the next one tries again
            gpu_begin_screen(idx, box, false);
            return;
        }
        gpu_target_ready(keep);
    }
    let c = if has_part { Box { max(part.x0, x0), max(part.y0, y0), min(part.x1, x1), min(part.y1, y1) } }
            else { Box { x0, y0, x1, y1 } };
    if c.x1 / 2 > c.x0 / 2 && c.y1 / 2 > c.y0 / 2 {
        gpu_copy(level[1], keep, c.x0 / 2, c.y0 / 2, c.x1 / 2 - c.x0 / 2, c.y1 / 2 - c.y0 / 2);
    }
    gpu_everything_barrier();
    gpu_begin_screen(idx, box, false);
}

// A terminal's glow, made again only when what it shows has changed: its bright pixels at half size
// (thin strokes are kept, not averaged away), then blurred across and down. Drawn over the window
// each frame, it costs one sample a pixel; see-through terminals redraw whenever what is behind
// them moves, and then the glow is only reused.
fn make_glow(w: Win&) {
    let gw = (w.img.w + 1) / 2;
    let gh = (w.img.h + 1) / 2;
    if w.glow[0].w != gw || w.glow[0].h != gh || w.glow[1].set == 0 {
        var ok = true;
        for k in 2 {
            if w.glow[k].image != 0 { trash_image(w.glow[k]); }
            ok = ok && gpu_make_target(w.glow[k], gw, gh);
        }
        if !ok { // no glow for now (glow[0].set is 0, so none is drawn); tried again next frame
            for k in 2 { if w.glow[k].image != 0 { trash_image(w.glow[k]); } }
            w.glow_dirty = false;
            return;
        }
    }
    for k in 2 { gpu_discard(w.glow[k]); } // what they held is not needed; a frame still drawing with it goes first
    let spread = bloom_radius / 4;         // the Gaussian's sigma, in half-size pixels
    let step = max(spread / 2, 1.0);       // nine taps, four each way, reach two sigmas
    let a = Rect { 0, 0, gw, gh };
    for pass in 3 { // bright pixels, across, down
        if pass > 0 { gpu_everything_barrier(); }
        let p = Push { rect: f4(0, 0, gw, gh), screen: f2(gw, gh), dim: if pass > 0 { 1 } else { 0 }, sigma: spread / step,
                       shadow_off: f2(if pass == 1 { step / gw } else { 0 }, if pass == 2 { step / gh } else { 0 }),
                       bloom: [bloom_strength, bloom_radius, bloom_threshold, 0], .. };
        if pass == 0 { gpu_pass(PIPE_BLOOM, w.glow[0], w.img, a, p); }
        else if pass == 1 { gpu_pass(PIPE_BLOOM, w.glow[1], w.glow[0], a, p); }
        else { gpu_pass(PIPE_BLOOM, w.glow[0], w.glow[1], a, p); }
    }
    gpu_everything_barrier();
    w.glow_dirty = false;
}

// What is under the glass windows from wins[from] up changed in (x0,y0)-(x1,y1): that part of their
// blurs is stale.
fn blur_under(from: i64, x0: i32, y0: i32, x1: i32, y1: i32) {
    for j in from..wins.len {
        let g .= wins[j];
        let m: i32 = GLASS_MARGIN;
        let gb = Box { g.x - m, g.y - m, g.x + frame_w(g) + m, g.y + frame_h(g) + m };
        guard g.glass && !(gb.x0 >= x1 || gb.y0 >= y1 || gb.x1 <= x0 || gb.y1 <= y0);
        let a = Box { max(x0, gb.x0), max(y0, gb.y0), min(x1, gb.x1), min(y1, gb.y1) };
        g.blur_stale = if g.blur_stale.x1 <= g.blur_stale.x0 { a } else { union(g.blur_stale, a) };
    }
}

// ------------------------------------------------------------------------ e-ink ---
var eink_on = false;      // the root's _CCOMP_EINK
var eink_w: i32 = 0;      // the screen and format its images were made for; 0: none
var eink_h: i32 = 0;
var eink_format: i32 = 0;
var eink_fresh = false;   // the panel holds nothing yet, or a full refresh: start it from the picture
var eink_last: f64 = 0;   // when it last drew
var eink_flashed: f64 = 0; // when a full refresh began; 0: none going on
var eink_changed: f64 = 0; // when something on the screen last changed
var eink_settling = false; // pixels are still on their way to their new levels: draw again, though nothing changed
let FLASH_MS = 120;        // each half of the refresh flash: inverted, then blank

fn eink_free() {
    gpu_eink_free();
    eink_w = 0;
    eink_h = 0;
    eink_format = 0;
}

// A full refresh: the flash, and a panel with no ghosts.
fn eink_refresh() {
    if !eink_on { return; }
    eink_fresh = true;
    eink_flashed = if eink_flash { now() } else { 0 };
    changed_all();
}

// _CCOMP_EINK changed. Its images are made at the next frame, and freed as soon as it is off.
fn eink_switch(want: bool) {
    var on = want;
    if on && !can_eink() {
        warn("e-ink needs a screen that can be copied to and from, in 8-bit RGBA or BGRA");
        on = false;
    }
    if on == eink_on { return; }
    eink_on = on;
    if on {
        eink_refresh();
    } else {
        eink_free();
        eink_settling = false;
        changed_all();
    }
}

fn eink_push(t_now: f64) -> EinkPush {
    // how far along things are: the pixels' change and the ghosts' fading go by time, not frames
    let dt: f32 = if eink_last > 0 && t_now - eink_last < 1 { (t_now - eink_last) as f32 } else { 1 };
    eink_last = t_now;
    let since = if eink_flashed > 0 { (t_now - eink_flashed) * 1000 } else { 1000000000.0 };
    let flash = if since < FLASH_MS { 1 } else if since < 2 * FLASH_MS { 2 } else { 0 };
    if flash == 0 { eink_flashed = 0; }
    return EinkPush {
        paper: [channel(eink_paper, 16), channel(eink_paper, 8), channel(eink_paper, 0), eink_grain],
        ink: [channel(eink_ink, 16), channel(eink_ink, 8), channel(eink_ink, 0), eink_color],
        tone: [eink_contrast, eink_gamma, eink_levels, eink_ghost],
        step: [if eink_response > 0 { 1 - exp(-dt / eink_response) } else { 1 },
               if eink_ghost_fade > 0 { 1 - exp(-dt / eink_ghost_fade) } else { 1 },
               flash, if eink_invert { 1 } else { 0 }],
        size: [sw, sh], swap: info().bgra, fresh: if eink_fresh || flash != 0 { 1 } else { 0 }
    };
}

// ------------------------------------------------------------------------ frames ---
// Each frame buffer of the swapchain still shows what it was last drawn with. What changed since:
// the boxes of the frames drawn after it, kept for a while.
let HISTORY = 16;
struct Hist { all: bool, reg: Region }
var history: Hist[HISTORY];
var sc_drawn: i64[8];      // frame number each buffer was last drawn as; 0 = never
var sc_serial: i64 = 0;    // the swapchain sc_drawn is about
var render_cpu: f64 = 0;   // CPU seconds spent drawing, for CCOMP_DEBUG

fn render() {
    // the last frame on the screen first: frames never queue up behind it, and the windows' contents
    // are copied as late as they can be
    gpu_wait_present();
    let cpu0 = cpu_now();
    // animations that have run their course
    let t_now = now();
    var i = wins.len - 1;
    while i >= 0 {
        let was = wins[i].anim;
        if was != AN_NONE && t_now - wins[i].anim_start >= anim_time(was) {
            wins[i].anim = AN_NONE;
            redraw_all = true; // its last frame: every buffer must lose the half-faded picture
            if was == AN_CLOSE { remove_win_at(i, true); }
            else if was == AN_HIDE && !wins[i].mapped { drop_image(wins[i]); }
        }
        i -= 1;
    }
    var copied = false;
    var animating = false;
    for &w in wins {
        animating = animating || w.anim != AN_NONE;
        let had = w.img.image != 0;
        ensure_image(w);
        if !had && w.img.image != 0 { copied = true; } // its first copy must be done before it is drawn
        if w.changed && w.img.image != 0 {
            copy_contents(w);
            copied = true;
        }
    }
    if copied { x_copies_done(); } // the X server has done the copies before the GPU reads them
    gpu_await_copies(wallpaper);
    for &w in wins { gpu_await_copies(w.img); }
    x_flush();
    var inked = eink_on && can_eink(); // e-ink redraws every pixel, from the whole frame
    let blur_ok = can_blur();
    if animating || !partial_redraw || inked { redraw_all = true; }
    if redraw_all { blur_under(0, 0, 0, sw, sh); } // anything may have moved
    if !redraw_all {
        region_clip(pending);
        if pending.boxes.len == 0 { // nothing visible changed
            render_cpu += cpu_now() - cpu0;
            return;
        }
        // where what is under a glass window changed, its blur changes up to STALE_SPREAD away, which
        // changes what the glass above it sees in turn; to blur that again, all that the blur reads
        // there must be drawn again too
        for j in wins.len {
            guard blur_ok && wins[j].glass && visible(wins[j]);
            if wins[j].blur.image == 0 {
                blur_under(j, wins[j].x, wins[j].y, wins[j].x + frame_w(wins[j]), wins[j].y + frame_h(wins[j]));
            }
            let b = wins[j].blur_stale;
            guard !(b.x1 <= b.x0);
            let r: i32 = STALE_READ;
            let sp: i32 = STALE_SPREAD;
            redraw_box(b.x0 - r, b.y0 - r, b.x1 + r, b.y1 + r);
            blur_under(j + 1, b.x0 - sp, b.y0 - sp, b.x1 + sp, b.y1 + sp);
        }
        region_clip(pending);
    }
    // e-ink's images, made once it is on and again when the screen changes
    if inked && (eink_w != sw || eink_h != sh || eink_format != info().format) {
        if gpu_eink_make() {
            eink_w = sw;
            eink_h = sh;
            eink_format = info().format;
            eink_fresh = true;
        } else {
            warn("no room for e-ink's images; e-ink is off");
            eink_on = false;
            inked = false;
        }
    }
    frames_drawn += 1;
    let frame = frames_drawn;
    history[frame % HISTORY] = Hist { all: redraw_all, reg: pending };
    redraw_all = false;
    pending.boxes.clear();

    gpu_wait_slot();
    empty_trash(frame - FRAMES); // every frame before this slot's last one is finished
    let idx = gpu_acquire();
    if idx < 0 { // the swapchain was out of date, and is made again
        changed_all();
        return;
    }
    if sc_serial != gpu_swapchain_serial() { // a new swapchain: none of its buffers shows anything yet
        sc_serial = gpu_swapchain_serial();
        sc_drawn = [0; 8];
    }
    // what this buffer needs redrawn: everything that changed since it was last drawn
    var all = sc_drawn[idx] == 0 || frame - sc_drawn[idx] >= HISTORY;
    var need = Region { boxes: [] };
    var f = sc_drawn[idx] + 1;
    while !all && f <= frame {
        all = history[f % HISTORY].all;
        for b in history[f % HISTORY].reg.boxes { region_add(need, b.x0, b.y0, b.x1, b.y1); }
        f += 1;
    }
    if all {
        need.boxes.clear();
        need.boxes.push(Box { 0, 0, sw, sh });
    }
    var bb = Box { sw, sh, 0, 0 }; // the box round all of it
    for b in need.boxes { bb = Box { min(bb.x0, b.x0), min(bb.y0, b.y0), max(bb.x1, b.x1), max(bb.y1, b.y1) }; }
    if empty(bb) { bb = Box { 0, 0, 1, 1 }; } // a buffer already up to date
    sc_drawn[idx] = frame;
    gpu_record();

    if wallpaper.image != 0 { gpu_borrow(wallpaper, false); }
    for w in wins { if visible(w) { gpu_borrow(w.img, false); } }
    if bloom_strength > 0 { // glows of terminals whose text changed
        for &w in wins { if w.bold_gradient && visible(w) && (w.glow_dirty || w.glow[0].image == 0) { make_glow(w); } }
    }
    gpu_screen_ready(idx, all); // keep what the buffer shows unless all of it is redrawn
    let box = Rect { bb.x0, bb.y0, bb.x1 - bb.x0, bb.y1 - bb.y0 };
    gpu_begin_screen(idx, box, all);

    var part: Rect[..MAX_BOXES] = []; // each box of it, as a scissor
    for b in need.boxes { part.push(Rect { b.x0, b.y0, b.x1 - b.x0, b.y1 - b.y0 }); }
    for p in part {
        gpu_scissor(p);
        if wallpaper.image != 0 {
            draw_quad(wallpaper, f4(0, 0, wallpaper.w, wallpaper.h), 0, 0, 0, 1, FULL_UV, 0);
        } else if !all {
            gpu_clear(p);
        }
    }
    let reach = abs(3 * shadow_sigma + 4 + max(shadow_dx, shadow_dy)); // how far a glow reaches
    for &w in wins {
        guard visible(w);
        var on: i64[..MAX_BOXES] = []; // the boxes it reaches into
        for b, k in need.boxes {
            if !(w.x - reach >= b.x1 || w.y - reach >= b.y1 || w.x + frame_w(w) + reach <= b.x0 || w.y + frame_h(w) + reach <= b.y0) {
                on.push(k);
            }
        }
        guard on.len > 0; // nothing of it to redraw
        let full = fullscreen(w);
        let flat = w.kind == K_FLAT || full;
        let focused = w.client == active;
        let r: f32 = if flat || w.kind == K_NOSHADOW { 0 } else if w.kind == K_POPUP { popup_radius } else { radius };
        var shadow: f32 = if flat || w.kind == K_NOSHADOW { 0 } else { shadow_opacity };
        if w.kind == K_NORMAL && !focused { shadow *= inactive_shadow; } // the focused window glows most
        let dim: f32 = if w.kind == K_NORMAL && !full && !focused { inactive_dim } else { 0 };
        let rect, opacity = placement(w, t_now);
        if w.glass && blur_ok { // stained glass: the blurred picture of what is under it so far
            let m: i32 = GLASS_MARGIN;
            let b = w.blur_stale;
            if w.blur.image == 0 || w.anim != AN_NONE { // all of it, where it is drawn now
                blur_behind(idx, box, rect[0] as i32 - m, rect[1] as i32 - m, (rect[0] + rect[2]) as i32 + m,
                            (rect[1] + rect[3]) as i32 + m, w.blur, b, false);
            } else if b.x1 > b.x0 { // only around what changed: that, and as far as a change spreads
                let rd: i32 = STALE_READ;
                let sp: i32 = STALE_SPREAD;
                blur_behind(idx, box, b.x0 - rd, b.y0 - rd, b.x1 + rd, b.y1 + rd, w.blur,
                            Box { b.x0 - sp, b.y0 - sp, b.x1 + sp, b.y1 + sp }, true);
            }
            w.blur_stale = Box { 0, 0, 0, 0 };
        }
        let sx = rect[2] / frame_w(w); // scaled if animating
        let sy = rect[3] / frame_h(w);
        bold_marker[3] = if w.bold_gradient { 1 } else { 0 };
        border_grad[3] = if w.kind == K_NORMAL && focused && border_color.len > 0 { 1 } else { 0 };
        if w.bold_gradient {
            for k in 3 { bold_marker[k] = channel(bold_color, 16 - 8 * k); }
            bold_grad = f4(gradient_line, gradient_first + w.bw, gradient_top / 100.0, gradient_bottom / 100.0);
        }
        for k in on { // the same in each box it reaches into
            gpu_scissor(part[k]);
            if w.glass && blur_ok && w.blur.set != 0 { // none when the window is too small to blur
                // flat windows and popups draw their own corners; their glass is rounded to match (cbar, ccard, cmenu)
                let gr = min(if (flat || w.kind == K_POPUP) && !full { glass_flat_radius } else { r }, rect[3] / 2);
                let p = Push { rect: rect, screen: f2(sw, sh), radius: gr, dim: glass_brightness, sigma: glass_saturation,
                               opacity: opacity, margin: 1,
                               shadow_color: [channel(glass_tint, 16), channel(glass_tint, 8), channel(glass_tint, 0),
                                              glass_tint_amount], .. };
                gpu_draw(PIPE_GLASS, w.blur, p);
            }
            if w.npieces == 0 {
                draw_quad(w.img, rect, r, dim, shadow, opacity, FULL_UV, if w.kind == K_NORMAL && !full { border_width * sx } else { 0 });
            }
            for pc in w.piece[..max(w.npieces, 0)] {
                let fw = frame_w(w);
                let fh = frame_h(w);
                let uv = f4(pc.x / (fw as f32), pc.y / (fh as f32), pc.w / (fw as f32), pc.h / (fh as f32));
                draw_quad(w.img, f4(rect[0] + pc.x * sx, rect[1] + pc.y * sy, pc.w * sx, pc.h * sy), r, dim, shadow, opacity, uv, 0);
            }
            if w.glow[0].set != 0 && bloom_strength > 0 { // its glow, added over it
                let uv = f4(0, 0, w.img.w / (2.0 * w.glow[0].w), w.img.h / (2.0 * w.glow[0].h));
                bloom[0] = bloom_strength;
                bloom[3] = 1;
                draw_quad(w.glow[0], rect, r, dim, 0, opacity, uv, 0);
                bloom[3] = 0;
            }
        }
    }
    bold_marker[3] = 0;
    gpu_end_rendering();

    if inked {
        let p = eink_push(t_now);
        gpu_eink_draw(idx, p, eink_fresh);
        eink_fresh = false;
    }
    if wallpaper.image != 0 { gpu_borrow(wallpaper, true); }
    for w in wins { if visible(w) { gpu_borrow(w.img, true); } }
    gpu_submit(idx, inked, frame);
    if animating { dirty = true; } // the next frame moves them on
    // e-ink's pixels are still changing a while after the screen did, and a refresh flashes
    eink_settling = inked && ((eink_response > 0 && t_now - eink_changed < 5 * eink_response) || eink_flashed > 0);
    render_cpu += cpu_now() - cpu0;
}

// The ordinary window highest up: what decides whether the screen can show it directly. Popups,
// notifications and bars above it don't count: the X server draws those itself while compositing
// is off, so a notification over a game doesn't switch compositing on and off again (a see-through
// one shows its corners black meanwhile). -1: none.
fn top_window() -> i64 {
    var i = wins.len - 1;
    while i >= 0 {
        let w .= wins[i];
        if w.mapped && !w.dead && !w.ghost && w.kind == K_NORMAL { return i; }
        i -= 1;
    }
    return -1;
}

// With a fullscreen window on top, stop compositing and let the screen show it directly; take
// over again when that changes.
fn check_fullscreen() {
    if !unredirect_fullscreen { return; }
    let top = top_window();
    let want = !(eink_on && can_eink()) && top >= 0 && wins[top].depth != 32 && fullscreen(wins[top]); // e-ink must see it
    if want == unredirected { return; }
    gpu_idle();
    unredirected = want;
    if debug() { warn(if want { "fullscreen window on top: shown directly" } else { "compositing again" }); }
    if want {
        x_redirect(false);
        x_show_overlay(false);
        var i = wins.len - 1;
        while i >= 0 {
            if wins[i].dead {
                remove_win_at(i, true);
            } else {
                wins[i].anim = AN_NONE;
                drop_image(wins[i]); // their pixmaps go with the redirection
                wins[i].stale = true;
            }
            i -= 1;
        }
    } else {
        x_redirect(true);
        x_show_overlay(true);
        for &w in wins { w.stale = true; }
        changed_all();
    }
    x_flush();
}

// ------------------------------------------------------------------------ events ---
fn handle(e: const Event&) {
    if e.kind == EV_DAMAGE {
        let i = find_win(e.window);
        guard i >= 0 else { return; }
        let w .= wins[i];
        // Damage counts from inside the window's border; the pixmap, and w.x, from outside it
        let d = Box { e.x + w.bw, e.y + w.bw, e.x + w.bw + e.w, e.y + w.bw + e.h };
        w.cbox = if !w.changed || w.cbox.x1 <= w.cbox.x0 { d } else { union(w.cbox, d) };
        w.changed = true;
        let g: i32 = if w.bold_gradient && bloom_strength > 0 { bloom_radius as i32 + 1 } else { 0 }; // its glow reaches past it
        if w.mapped {
            redraw_box(w.x + d.x0 - g, w.y + d.y0 - g, w.x + d.x1 + g, w.y + d.y1 + g);
            blur_under(i + 1, w.x + d.x0 - g, w.y + d.y0 - g, w.x + d.x1 + g, w.y + d.y1 + g);
        }
        dirty = true;
    } else if e.kind == EV_SHAPE {
        let i = if e.flag != 0 { find_win(e.window) } else { -1 };
        if i >= 0 {
            read_shape(wins[i]);
            changed_all();
        }
    } else if e.kind == EV_CREATE {
        if e.other == root { add_win(e.window, -1); }
    } else if e.kind == EV_DESTROY {
        let i = find_win(e.window);
        guard i >= 0 else { return; }
        if wins[i].img.set != 0 && wins[i].anim == AN_HIDE { // closed: finish as a closing, from our copy
            wins[i].dead = true;
            start_anim(wins[i], AN_CLOSE);
            if wins[i].anim == AN_NONE { remove_win_at(i, true); }
        } else {
            remove_win_at(i, true);
        }
    } else if e.kind == EV_REPARENT {
        if e.other == root { add_win(e.window, -1); } else { remove_win(e.window, false); }
    } else if e.kind == EV_MAP {
        let i = find_win(e.window);
        guard i >= 0 else { return; }
        let w .= wins[i];
        w.mapped = true;
        guard !w.ghost else { return; }
        w.stale = true;
        w.override = e.flag != 0;
        classify(w);
        read_shape(w);
        start_anim(w, if w.ever_mapped { AN_SHOW } else { AN_OPEN });
        w.ever_mapped = true;
        changed_all();
    } else if e.kind == EV_UNMAP {
        let i = find_win(e.window);
        guard i >= 0 else { return; }
        let w .= wins[i];
        w.mapped = false;
        if w.img.set != 0 { start_anim(w, AN_HIDE); } // fades out from the last picture of it
        if w.anim != AN_HIDE { drop_image(w); }
        changed_all();
    } else if e.kind == EV_CONFIGURE {
        if e.window == root { // the screen changed size
            sw = e.w;
            sh = e.h;
            gpu_resize(sw, sh);
            make_levels();
            changed_all();
            return;
        }
        let i = find_win(e.window);
        guard i >= 0 else { return; }
        {
            let w .= wins[i];
            let moved = w.x != e.x || w.y != e.y;
            let resized = w.w != e.w || w.h != e.h || w.bw != e.bw;
            if resized && !w.ghost { w.stale = true; }
            if (moved || resized) && w.mapped && w.img.set != 0 && w.anim != AN_OPEN { start_anim(w, AN_MOVE); } // from where it is
            w.x = e.x;
            w.y = e.y;
            w.w = e.w;
            w.h = e.h;
            w.bw = e.bw;
            w.override = e.flag != 0;
            if resized && !w.ghost { read_shape(w); }
        }
        restack(e.window, e.other);
        changed_all();
    } else if e.kind == EV_CIRCULATE {
        let top = if wins.len > 0 { wins[wins.len - 1].id } else { 0 };
        restack(e.window, if e.flag != 0 { top } else { 0 });
        changed_all();
    } else if e.kind == EV_PROPERTY {
        if e.window == root && e.atom == atoms[A_ACTIVE] {
            active = x_prop32(root, atoms[A_ACTIVE]);
            changed_all();
        } else if e.window == root && (e.atom == atoms[A_ROOTPMAP] || e.atom == atoms[A_ESETROOT]) {
            load_wallpaper();
        } else if e.window == root && e.atom == atoms[A_EINK] {
            eink_switch(x_prop32(root, atoms[A_EINK]) != 0);
        } else if e.atom == atoms[A_TYPE] || e.atom == ATOM_WM_CLASS || e.atom == atoms[A_WM_STATE] {
            let i = find_win(e.window);
            if i >= 0 && wins[i].mapped && !wins[i].ghost {
                classify(wins[i]);
                changed_all();
            }
        }
    }
}

fn add_children() {
    var kids: u32[4096] = [0; 4096];
    let n = min(x_children(root, kids), kids.len);
    for k in kids[..max(n, 0)] { add_win(k, -1); } // bottom to top
}

fn pad_right(out: u8[>..]&, s: const u8[:], width: i64) {
    out.append(s);
    for i in s.len..width { out.push(' '); }
}

fn list_windows() {
    add_children();
    let kinds = ["normal", "popup", "flat", "noshadow"];
    let top = top_window();
    var i = wins.len - 1;
    while i >= 0 {
        let w .= wins[i];
        if w.mapped && !w.ghost {
            var line: u8[>..] = [];
            line.append("0x");
            format_int(line, w.id, 16, 8, '0');
            line.push(' ');
            pad_right(line, kinds[w.kind], 8);
            line.append(" depth ");
            format_int(line, w.depth, 10, 2, ' ');
            line.push(' ');
            format_int(line, w.w, 10, 4, ' ');
            line.push('x');
            pad_right(line, str(w.h), 4);
            line.append(" at ");
            format_int(line, w.x, 10, 5, ' ');
            line.push(',');
            pad_right(line, str(w.y), 5);
            if fullscreen(w) { line.append(" fullscreen"); }
            if w.override { line.append(" override"); }
            print(line);
            if i == top {
                print("  -> top ordinary window: ",
                      if w.depth != 32 && fullscreen(w) { "would be shown directly" } else { "would be composited" });
            }
        }
        i -= 1;
    }
}

// x as text with `digits` decimals, as %.Nf (x >= 0).
fn fixed(x: f64, digits: i64) -> u8[>..] {
    var scale: i64 = 1;
    for i in digits { scale *= 10; }
    let t = (x * scale + 0.5) as i64;
    var out: u8[>..] = [];
    format(out, t / scale, ".");
    format_int(out, t % scale, 10, digits, '0');
    return out;
}

fn main() {
    let t_start = now();
    // first: cwal's reload sends SIGUSR1, whose default action would end ccomp while it starts up
    sig_install();
    var scr = default<Screen>();
    if !x_connect(scr) { die("cannot open the display"); }
    root = scr.root;
    sw = scr.w;
    sh = scr.h;
    for name, k in atom_names { atoms[k] = x_intern(name); }
    let argv = args();
    if argv.len > 1 && argv[1] == "-e" { // the running ccomp sees the property change
        var on: u32 = if x_prop32(root, atoms[A_EINK]) == 0 { 1 } else { 0 };
        if argv.len > 2 {
            let v, ok = parse_int(argv[2]);
            on = if ok && v != 0 { 1 } else { 0 };
        }
        x_set_prop32(root, atoms[A_EINK], on);
        x_flush();
        return;
    }
    if argv.len > 1 && argv[1] == "-l" {
        x_init_damage();
        list_windows();
        return;
    }

    let err = x_take_over(); // only one compositor at a time: the owner of _NET_WM_CM_S0
    if err == 1 { die("another compositor is running"); }
    if err == 2 { die("the X server needs Composite, Damage, XFixes and DRI3"); }
    if err == 3 { die("no overlay window"); }
    overlay = x_overlay();

    x_grab(true); // nothing changes while the windows are taken over
    x_watch_root();
    x_redirect(true);
    add_children();
    x_grab(false);
    active = x_prop32(root, atoms[A_ACTIVE]);
    x_flush();

    gpu_init(sw, sh, SPV_VERT, SPV_FRAG, SPV_BLUR, SPV_GLASS, SPV_BLOOM, SPV_EINK);
    make_levels();
    load_wallpaper();
    load_colors();
    eink_switch(x_prop32(root, atoms[A_EINK]) != 0); // left on by the last ccomp, or set before it started

    var t_ready: f64 = 0;
    var e = default<Event>();
    loop {
        while x_poll_event(e) { handle(e); }
        if x_error() {
            warn("lost the connection to the X server");
            break;
        }
        let s = sig_take();
        if s & 1 != 0 {
            if debug() { warn(str("quitting on signal ", sig_last())); }
            break;
        }
        if s & 2 != 0 { // as cbar: re-read the colour file
            load_colors();
            changed_all();
        }
        if s & 4 != 0 { eink_refresh(); } // e-ink: a full refresh
        check_fullscreen();
        if (dirty || eink_settling) && !unredirected {
            if dirty { eink_changed = now(); }
            dirty = false;
            render(); // waits for vsync when frames queue up, which paces the loop
            if t_ready == 0 { t_ready = now(); }
            continue;
        }
        if !x_wait() {
            warn("waiting for the X server failed");
            break;
        }
    }
    gpu_idle();
    empty_trash(frames_drawn);
    if debug() {
        let run = now() - t_ready;
        let per_frame = if frames_drawn > 0 { render_cpu / frames_drawn * 1000 } else { 0 };
        warn(str("first frame ", fixed((t_ready - t_start) * 1000, 1), " ms after start; ", frames_drawn, " frames in ",
                 fixed(run, 1), " s (", fixed(frames_drawn / run, 1), " a second); ", fixed(per_frame, 2),
                 " ms of CPU a frame; ", fixed(100 * cpu_now() / (now() - t_start), 1), "% of one core overall"));
    }
    if !unredirected { x_redirect(false); }
    x_release_overlay();
    x_flush();
}
