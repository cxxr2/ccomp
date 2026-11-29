// Settings, compiled in: edit them here and run make. The same as ../config.def.h, in Goose.

// corners
let radius: f32 = 12;           // windows
let border_width: f32 = 1;      // your window manager's border width (i3: default_border pixel N), drawn round the corners; 0 if none
// the focused window's border as a gradient: border_color, border_light % lighter at one end and
// border_dark % darker at the other, across the window at border_angle degrees (90 = top to bottom,
// 0 = left to right). border_color names a colour in colorfile (border_fallback if the file or the
// name is missing); "" keeps the window manager's own colours. Other windows always keep them.
let border_color = "";
let border_fallback: u32 = 0x405668;
let border_light: i32 = 40;
let border_dark: i32 = 30;
let border_angle: f32 = 90;
let popup_radius: f32 = 6;      // menus and tooltips

// colours read from a file of "name = #rrggbb" lines (polybar-style; pywal can write one from a
// template), for border_color and glow_key; "~/" is your home. "" reads nothing.
let colorfile = "";

// shadow: a soft copy of the window's shape behind it, in shadow_color. It can be a glow instead,
// a colour from colorfile lit up to glow_brightness, which shows as light on a dark desktop:
// e.g. glow_key "background-alt", glow_brightness 0.6, shadow_dy 0.
let glow_key = "";               // "" = shadow_color as it is
let glow_brightness: f32 = 0;    // 0..1: the brightest channel is lifted to this; 0 = as it is
let shadow_color: u32 = 0x000000;
let shadow_opacity: f32 = 0.5;   // 0 = no glow or shadow
let shadow_sigma: f32 = 16;      // softness, in pixels
let shadow_dx: f32 = 0;
let shadow_dy: f32 = 6;
let inactive_shadow: f32 = 0.6;  // windows not in use get this much of it

// windows not in use
let inactive_dim: f32 = 0.08;    // 0 = off

// never rounded, shadowed or dimmed: bars and desktop widgets, by WM_CLASS
let flat_classes = ["Eww", "Conky"]; // docks and desktop windows are flat already

// animations, in seconds (0 = off); only ordinary windows animate, bars and popups appear at once
let open_time: f32 = 0.18;       // a new window grows in
let open_scale: f32 = 0.94;      // from this size
let close_time: f32 = 0.12;      // a closed window shrinks away
let show_time: f32 = 0.08;       // switching workspace: windows fade in
let hide_time: f32 = 0.06;       // and out
let move_time: f32 = 0.15;       // a window moved or resized slides into place

// a fullscreen window on top (a game, a video) is shown directly, without compositing
let unredirect_fullscreen = true;

// bold text with a gradient: in terminals of these WM_CLASSes, text in bold_color (set
// the terminal to draw bold text in it: in Alacritty, colors.primary.bright_foreground with
// colors.draw_bold_text_with_bright_colors), and coloured bold text in the bright colours of
// gradient_palette, is drawn lighter at the top of each line and darker at the bottom.
// gradient_line is the terminal's line height in pixels and gradient_first where its first line
// starts (its top padding); they must match the font, so zooming the terminal puts the gradient
// out of step until it is back to its size. Off by default (gradient_top and gradient_bottom 0),
// as it only looks right once these match your terminal.
let gradient_classes = ["Alacritty", "kitty", "URxvt", "XTerm"]; // also where bloom applies
let bold_color: u32 = 0xe8e4e3;
let gradient_palette = "~/.config/alacritty/alacritty.toml"; // an Alacritty theme's [colors.bright]: coloured bold text; "" for none
let gradient_line: i32 = 20;     // e.g. Iosevka 11.25 in Alacritty
let gradient_first: i32 = 25;    // Alacritty's window.padding.y
let gradient_top: i32 = 0;       // % lighter at the top of a line (e.g. 40)
let gradient_bottom: i32 = 0;    // % darker at the bottom (e.g. 30)

// bloom: in terminals of gradient_classes, text glows like on a CRT. The light of every colour
// brighter than bloom_threshold spreads bloom_radius pixels round it. Made for dark terminal themes:
// on a light one the background glows too.
let bloom_strength: f32 = 0;     // 0 = off; e.g. 0.8
let bloom_radius: f32 = 6;       // pixels
let bloom_threshold: f32 = 0.3;  // 0..1, of brightness: the dark background never glows

// stained glass: windows of these WM_CLASSes that are see-through (Alacritty with opacity below 1)
// show what is behind them blurred, its colours deepened, under their own contents.
let glass_classes = ["Alacritty", "kitty", "URxvt", "XTerm", "org.wezfurlong.wezterm"];
let glass_flat_radius: f32 = 14; // corners of the glass behind flat windows (bars), which round their own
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
// by the root window's _CCOMP_EINK property: ccomp -e (1 on, 0 off, nothing to switch it over), or
// anything else that sets it. pkill -USR2 ccomp gives it a full refresh, which clears the ghosts. While it is on, a fullscreen window is composited too, so it turns to paper as well.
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
