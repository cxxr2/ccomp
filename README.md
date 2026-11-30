# ccomp

An X11 compositor drawn with Vulkan. It gives windows rounded corners and soft shadows, and dims the ones not in use a little.

- Every top-level window is redirected (Composite) into a Vulkan image in memory ccomp lays out itself, which the X server sees as a pixmap through DRI3. It only copies and redraws the parts that changed (Damage).
- **Stained glass**: see-through windows of chosen classes show what's behind them blurred (dual Kawase) under their own contents.
- **Terminals** get a gradient on bold text and a CRT-like bloom around bright text.
- **Animations**: windows grow in when opened, shrink away when closed, fade on workspace switches and slide when moved.
- **Fullscreen unredirect**: compositing stops while a fullscreen window is on top.
- **E-ink mode**: a compute shader redraws each frame as electronic paper, with slow pixels and faint ghosts.

## Building

Needs Vulkan, xcb (composite, damage, xfixes, shape, dri3, sync) and `glslc`.

```sh
make            # copies config.def.h to config.h on the first build
make install    # to ~/.local/bin (PREFIX=... to change)
```

Settings are compiled in: edit `config.h` and run `make` again.

The defaults work on any setup: rounded corners, a soft black drop shadow, dimmed inactive windows, animations and blur behind see-through terminals, with your window manager's border colours. These effects are off by default because they need matching to your setup:

- **Border gradient and glow colours** from a colour file (`colorfile`, `border_color`, `glow_key`), e.g. a pywal template.
- **Bold-text gradient** in terminals (`gradient_top`, `gradient_bottom`). `gradient_line` and `gradient_first` must match your terminal's font and padding.
- **Bloom** around bright terminal text (`bloom_strength`). Made for dark terminal themes.

## Usage

```sh
ccomp                # run it (exits if another compositor is running)
ccomp -e [1|0]       # e-ink on/off, or toggle; works beside a running ccomp
ccomp -l             # list windows as ccomp sees them; changes nothing
pkill -USR1 ccomp    # re-read the glow colour file
pkill -USR2 ccomp    # e-ink: full refresh, clears the ghosts
```

## Benchmark

Against picom v13 (GLX) with matching effects on the same desktop: ccomp uses about half the CPU and a third of the GPU time under load, and close to nothing when idle, because it only draws when something changed. Its weak spot is many small damage rectangles, which cost the X server far more under ccomp. Details, method and numbers: [bench/](bench/README.md).

![ccomp vs picom](bench/chart.svg)
