// Settings, compiled in: edit them here and run make. The same as ../config.def.h, in Goose.

// corners
let radius: f32 = 12;           // windows
let border_width: f32 = 1;      // i3's border (default_border pixel N): drawn round the corners
// the focused window's border, shaded like cbar's workspace pills: border_color, border_light % lighter at one
// end and border_dark % darker at the other, across the window at border_angle degrees (90 = top to
// bottom, as cbar's letters; 0 = left to right). border_color names a colour in colorfile; ""
// keeps i3's own. Without the file, border_fallback. Other windows keep i3's colours.
let border_color = "primary";
let border_fallback: u32 = 0x405668;    // cbar's primary: the workspace pills
let border_light: i32 = 40;
let border_dark: i32 = 30;
let border_angle: f32 = 90;
let popup_radius: f32 = 6;      // menus, tooltips, cmenu, winswitch: cbar's corners

// glow: a soft copy of the window's shape behind it, lighter than the dark desktop. Its colour comes
// from cbar's colour file, so it matches the bar: background-alt, the slate of cbar's current
// workspace (and of cmenu's and winswitch's highlight), lifted to glow_brightness. Without the file,
// shadow_color. For a plain shadow on a light wallpaper: glow_key "", shadow_color 0x000000,
// glow_brightness 0, shadow_dy 8.
let colorfile = "~/.cache/wal/colors-cbar";
let glow_key = "background-alt";
let glow_brightness: f32 = 0.6;  // 0..1: the brightest channel is lifted to this
let shadow_color: u32 = 0x5c6d71;
let shadow_opacity: f32 = 0;     // 0 = no glow or shadow
let shadow_sigma: f32 = 16;      // softness, in pixels
let shadow_dx: f32 = 0;
let shadow_dy: f32 = 0;
let inactive_shadow: f32 = 0.35; // windows not in use glow this much of it

// windows not in use
let inactive_dim: f32 = 0.08;    // 0 = off

// never rounded, shadowed or dimmed: bars and desktop widgets, by WM_CLASS
let flat_classes = ["cbar", "ccard", "cnotify", "Eww"];

// animations, in seconds (0 = off); only ordinary windows animate, bars and popups appear at once
let open_time: f32 = 0.18;       // a new window grows in
let open_scale: f32 = 0.94;      // from this size
let close_time: f32 = 0.12;      // a closed window shrinks away
let show_time: f32 = 0.08;       // switching workspace: windows fade in
let hide_time: f32 = 0.06;       // and out
let move_time: f32 = 0.15;       // a window moved or resized slides into place

// a fullscreen window on top (a game, a video) is shown directly, without compositing
let unredirect_fullscreen = true;

// bold text with a gradient, as cbar's: in terminals of these WM_CLASSes, text in bold_color (set
// the terminal to draw bold text in it: in Alacritty, colors.primary.bright_foreground with
// colors.draw_bold_text_with_bright_colors), and coloured bold text in the bright colours of
// gradient_palette, is drawn lighter at the top of each line and darker at the bottom.
// gradient_line is the terminal's line height in pixels and gradient_first where its first line
// starts (its top padding); they must match the font, so zooming the terminal puts the gradient
// out of step until it is back to its size.
let gradient_classes = ["Alacritty"];
let bold_color: u32 = 0xe8e4e3;
let gradient_palette = "/home/user/.config/alacritty/colors-alacritty.toml"; // its [colors.bright]: coloured bold text
let gradient_line: i32 = 20;     // Iosevka 11.25 in Alacritty
let gradient_first: i32 = 25;    // Alacritty's window.padding.y
let gradient_top: i32 = 40;      // % lighter at the top of a line
let gradient_bottom: i32 = 30;   // % darker at the bottom

// bloom: in terminals of gradient_classes, text glows like on a CRT. The light of every colour
// brighter than bloom_threshold spreads bloom_radius pixels round it.
let bloom_strength: f32 = 0.8;   // 0 = off
let bloom_radius: f32 = 6;       // pixels
let bloom_threshold: f32 = 0.3;  // 0..1, of brightness: the dark background never glows

// stained glass: windows of these WM_CLASSes that are see-through (Alacritty with opacity below 1)
// show what is behind them blurred, its colours deepened, under their own contents.
// cbar's pill and popups, the cards, the launcher, notifications.
let glass_classes = ["Alacritty", "cbar", "ccard", "cmenu", "cnotify"];
let glass_flat_radius: f32 = 14; // corners of the glass behind flat windows (cbar), which round their own
let glass_levels: i32 = 3;       // blur strength: halvings, 1..4
let glass_spread: f32 = 1.5;     // how far each pass reaches
let glass_saturation: f32 = 1.7; // 1 = colours as they are
let glass_brightness: f32 = 0.9;
let glass_tint: u32 = 0x000000;  // a colour laid over it ...
let glass_tint_amount: f32 = 0;  // ... this much, 0..1

// redraw only what changed (true), or the whole screen on every change (false: more GPU work, but
// if a piece of an old picture is ever left on screen, this rules ccomp's bookkeeping out)
let partial_redraw = true;

// e-ink: the whole screen as electronic paper, in greys between ink and paper. Switched on and off
// by the root window's _CCOMP_EINK property: the switch in cbar's dashboard, or ccomp -e (1 on,
// 0 off, nothing to switch it over). pkill -USR2 ccomp gives it a full refresh, which clears the
// ghosts. While it is on, a fullscreen window is composited too, so it turns to paper as well.
let eink_paper: u32 = 0xf2edde;
let eink_ink: u32 = 0x1f1f24;
let eink_grain: f32 = 0.05;      // the paper's texture; 0 = smooth
let eink_contrast: f32 = 1.1;
let eink_gamma: f32 = 1.0;       // above 1 darkens the middle greys
let eink_levels: i32 = 16;       // greys the panel can show, dithered between; 0 = any
let eink_color: f32 = 0;         // 0 = black and white (Carta); about 0.4 = the muted colour of Kaleido
let eink_invert = false;         // true: a dark theme comes out as ink on paper (and photos as negatives)
let eink_response: f32 = 0.06;   // seconds a pixel takes to change most of the way; 0 = at once
let eink_ghost: f32 = 0.08;      // how much of what was there before stays behind; 0 = none
let eink_ghost_fade: f32 = 4;    // seconds a ghost takes to fade most of the way
let eink_flash = true;           // a full refresh flashes the picture inverted, then blank, as a panel does
