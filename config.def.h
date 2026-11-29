/* Default settings; copied to config.h on the first build. Edit config.h and run make. */

/* corners */
static const float radius       = 12;    /* windows */
static const float border_width = 1; /* i3's border (default_border pixel N): drawn round the corners */
/* the focused window's border, shaded like cbar's workspace pills: border_color, border_light % lighter at one
 * end and border_dark % darker at the other, across the window at border_angle degrees (90 = top to
 * bottom, as cbar's letters; 0 = left to right). border_color names a colour in colorfile; ""
 * keeps i3's own. Without the file, border_fallback. Other windows keep i3's colours. */
static const char border_color[]       = "primary";
static const uint32_t border_fallback  = 0x405668; /* cbar's primary: the workspace pills */
static const int border_light          = 40;
static const int border_dark           = 30;
static const float border_angle        = 90;
static const float popup_radius = 6;     /* menus, tooltips, cmenu, winswitch: cbar's corners */

/* glow: a soft copy of the window's shape behind it, lighter than the dark desktop. Its colour comes
 * from cbar's colour file, so it matches the bar: background-alt, the slate of cbar's current
 * workspace (and of cmenu's and winswitch's highlight), lifted to glow_brightness. Without the file,
 * shadow_color. For a plain shadow on a light wallpaper: glow_key "", shadow_color 0x000000,
 * glow_brightness 0, shadow_dy 8. */
static const char colorfile[]      = "~/.cache/wal/colors-cbar";
static const char glow_key[]       = "background-alt";
static const float glow_brightness = 0.6f; /* 0..1: the brightest channel is lifted to this */
static const uint32_t shadow_color = 0x5c6d71;
static const float shadow_opacity  = 0;    /* 0 = no glow or shadow */
static const float shadow_sigma    = 16; /* softness, in pixels */
static const float shadow_dx       = 0;
static const float shadow_dy       = 0;
static const float inactive_shadow = 0.35f; /* windows not in use glow this much of it */

/* windows not in use */
static const float inactive_dim = 0.08f; /* 0 = off */

/* never rounded, shadowed or dimmed: bars and desktop widgets, by WM_CLASS */
static const char *flat_classes[] = {"cbar", "ccard", "cnotify", "cdrip", "Eww", NULL}; /* cdrip: cnotify's drip window */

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
/* bold text with a gradient, as cbar's: in terminals of these WM_CLASSes, text in bold_color (set
 * the terminal to draw bold text in it: in Alacritty, colors.primary.bright_foreground with
 * colors.draw_bold_text_with_bright_colors), and coloured bold text in the bright colours of
 * gradient_palette, is drawn lighter at the top of each line and darker at the bottom.
 * gradient_line is the terminal's line height in pixels and gradient_first where its first line
 * starts (its top padding); they must match the font, so zooming the terminal puts the gradient
 * out of step until it is back to its size. */
static const char *gradient_classes[] = {"Alacritty", NULL};
static const uint32_t bold_color   = 0xe8e4e3;
static const char gradient_palette[] = "/home/user/.config/alacritty/colors-alacritty.toml"; /* its [colors.bright]: coloured bold text */
static const int gradient_line     = 20;    /* Iosevka 11.25 in Alacritty */
static const int gradient_first    = 25;    /* Alacritty's window.padding.y */
static const int gradient_top      = 40;    /* % lighter at the top of a line */
static const int gradient_bottom   = 30;    /* % darker at the bottom */

/* bloom: in terminals of gradient_classes, text glows like on a CRT. The light of every colour
 * brighter than bloom_threshold spreads bloom_radius pixels round it. */
static const float bloom_strength  = 0.8f;  /* 0 = off */
static const float bloom_radius    = 6;     /* pixels */
static const float bloom_threshold = 0.3f;  /* 0..1, of brightness: the dark background never glows */

static const char *glass_classes[] = {"Alacritty", "cbar", "ccard", "cmenu", "cnotify", NULL}; /* cbar's pill and popups, the cards, the launcher, notifications */
static const float glass_flat_radius = 14;  /* corners of the glass behind flat windows (cbar), which round their own */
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
 * by the root window's _CCOMP_EINK property: the switch in cbar's dashboard, or ccomp -e (1 on,
 * 0 off, nothing to switch it over). pkill -USR2 ccomp gives it a full refresh, which clears the ghosts. While it is on, a fullscreen
 * window is composited too, so it turns to paper as well. */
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
