/* Default settings; copied to config.h on the first build. Edit config.h and run make. */

/* corners */
static const float radius       = 12;    /* windows */
static const float border_width = 1;    /* your window manager's border width (i3: default_border pixel N), drawn round the corners; 0 if none */
/* the focused window's border as a gradient: border_color, border_light % lighter at one end and
 * border_dark % darker at the other, across the window at border_angle degrees (90 = top to bottom,
 * 0 = left to right). border_color names a colour in colorfile (border_fallback if the file or the
 * name is missing); "" keeps the window manager's own colours. Other windows always keep them. */
static const char border_color[]       = "";
static const uint32_t border_fallback  = 0x405668;
static const int border_light          = 40;
static const int border_dark           = 30;
static const float border_angle        = 90;
static const float popup_radius = 6;     /* menus and tooltips */

/* colours read from a file of "name = #rrggbb" lines (polybar-style; pywal can write one from a
 * template), for border_color and glow_key; "~/" is your home. "" reads nothing. */
static const char colorfile[]      = "";

/* shadow: a soft copy of the window's shape behind it, in shadow_color. It can be a glow instead,
 * a colour from colorfile lit up to glow_brightness, which shows as light on a dark desktop:
 * e.g. glow_key "background-alt", glow_brightness 0.6, shadow_dy 0. */
static const char glow_key[]       = "";   /* "" = shadow_color as it is */
static const float glow_brightness = 0;    /* 0..1: the brightest channel is lifted to this; 0 = as it is */
static const uint32_t shadow_color = 0x000000;
static const float shadow_opacity  = 0.5f; /* 0 = no glow or shadow */
static const float shadow_sigma    = 16;   /* softness, in pixels */
static const float shadow_dx       = 0;
static const float shadow_dy       = 6;
static const float inactive_shadow = 0.6f; /* windows not in use get this much of it */

/* windows not in use */
static const float inactive_dim = 0.08f; /* 0 = off */

/* never rounded, shadowed or dimmed: bars and desktop widgets, by WM_CLASS */
static const char *flat_classes[] = {"Eww", "Conky", NULL}; /* docks and desktop windows are flat already */

/* animations, in seconds (0 = off); only ordinary windows animate, bars and popups appear at once */
static const float open_time  = 0.18f; /* a new window grows in */
static const float open_scale = 0.94f; /* from this size */
static const float close_time = 0.12f; /* a closed window shrinks away */
static const float show_time  = 0.08f; /* switching workspace: windows fade in */
static const float hide_time  = 0.06f; /* and out */
static const float move_time  = 0.15f; /* a window moved or resized slides into place */

/* a fullscreen window on top (a game, a video) is shown directly, without compositing */
static const int unredirect_fullscreen = 1;

/* stained glass: windows of these WM_CLASSes that are see-through (Alacritty with opacity below 1)
 * show what is behind them blurred, its colours deepened, under their own contents */
/* bold text with a gradient: in terminals of these WM_CLASSes, text in bold_color (set
 * the terminal to draw bold text in it: in Alacritty, colors.primary.bright_foreground with
 * colors.draw_bold_text_with_bright_colors), and coloured bold text in the bright colours of
 * gradient_palette, is drawn lighter at the top of each line and darker at the bottom.
 * gradient_line is the terminal's line height in pixels and gradient_first where its first line
 * starts (its top padding); they must match the font, so zooming the terminal puts the gradient
 * out of step until it is back to its size. Off by default (gradient_top and gradient_bottom 0),
 * as it only looks right once these match your terminal. */
static const char *gradient_classes[] = {"Alacritty", "kitty", "URxvt", "XTerm", NULL}; /* also where bloom applies */
static const uint32_t bold_color   = 0xe8e4e3;
static const char gradient_palette[] = "~/.config/alacritty/alacritty.toml"; /* an Alacritty theme's [colors.bright]: coloured bold text; "" for none */
static const int gradient_line     = 20;    /* e.g. Iosevka 11.25 in Alacritty */
static const int gradient_first    = 25;    /* Alacritty's window.padding.y */
static const int gradient_top      = 0;     /* % lighter at the top of a line (e.g. 40) */
static const int gradient_bottom   = 0;     /* % darker at the bottom (e.g. 30) */

/* bloom: in terminals of gradient_classes, text glows like on a CRT. The light of every colour
 * brighter than bloom_threshold spreads bloom_radius pixels round it. Made for dark terminal themes:
 * on a light one the background glows too. */
static const float bloom_strength  = 0;     /* 0 = off; e.g. 0.8 */
static const float bloom_radius    = 6;     /* pixels */
static const float bloom_threshold = 0.3f;  /* 0..1, of brightness: the dark background never glows */

static const char *glass_classes[] = {"Alacritty", "kitty", "URxvt", "XTerm", "org.wezfurlong.wezterm", NULL};
static const float glass_flat_radius = 14;  /* corners of the glass behind flat windows (bars), which round their own */
static const int glass_levels       = 3;     /* blur strength: halvings, 1..4 */
static const float glass_spread     = 1.5f;  /* how far each pass reaches */
static const float glass_saturation = 1.7f;  /* 1 = colours as they are */
static const float glass_brightness = 0.9f;
static const uint32_t glass_tint    = 0x000000; /* a colour laid over it ... */
static const float glass_tint_amount = 0;       /* ... this much, 0..1 */

/* redraw only what changed (1), or the whole screen on every change (0: more GPU work, but if a
 * piece of an old picture is ever left on screen, this rules ccomp's bookkeeping out) */
static const int partial_redraw = 1;

/* e-ink: the whole screen as electronic paper, in greys between ink and paper. Switched on and off
 * by the root window's _CCOMP_EINK property: ccomp -e (1 on, 0 off, nothing to switch it over), or
 * anything else that sets it. pkill -USR2 ccomp gives it a full refresh, which clears the ghosts.
 * While it is on, a fullscreen window is composited too, so it turns to paper as well. */
static const uint32_t eink_paper   = 0xf2edde;
static const uint32_t eink_ink     = 0x1f1f24;
static const float eink_grain      = 0.05f;  /* the paper's texture; 0 = smooth */
static const float eink_contrast   = 1.1f;
static const float eink_gamma      = 1.0f;   /* above 1 darkens the middle greys */
static const int eink_levels       = 16;     /* greys the panel can show, dithered between; 0 = any */
static const float eink_color      = 0;      /* 0 = black and white (Carta); about 0.4 = the muted colour of Kaleido */
static const int eink_invert       = 0;      /* 1: a dark theme comes out as ink on paper (and photos as negatives) */
static const float eink_response   = 0.06f;  /* seconds a pixel takes to change most of the way; 0 = at once */
static const float eink_ghost      = 0.08f;  /* how much of what was there before stays behind; 0 = none */
static const float eink_ghost_fade = 4;      /* seconds a ghost takes to fade most of the way */
static const int eink_flash        = 1;      /* a full refresh flashes the picture inverted, then blank, as a panel does */
