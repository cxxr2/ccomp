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

## Goose port

This branch also holds a full port of ccomp to [Goose](https://github.com/aardappel/goose), a memory-safe systems language with no heap. Goose keeps every value on a data stack the compiler manages, so it has no allocator and no garbage collector. The port does everything the C version does, with the same shaders and settings.

| File | What it holds |
| --- | --- |
| `goose/ccomp.goose` | All of the compositor's logic: the window list, damage tracking, animations, working out what each frame draws, fullscreen unredirect and e-ink |
| `goose/config.goose` | The settings, the same as `config.def.h` |
| `goose/native.c` | What Goose can't express directly: XCB replies, Vulkan create-info structs (structs of pointers), the dma-buf and sync-file ioctls, and signal handlers. These are plain functions that make no decisions; `ccomp.goose` calls them |
| `goose/ccomp.build` | Tells the Goose compiler to link `native.c` against Vulkan and the xcb libraries |

Vulkan handles pass between the two sides as `u64`s, and structs such as `Img` are laid out the same way on both sides. The SPIR-V shaders from `shaders/` are embedded into the binary with `embed_file`.

### Building

```sh
cd goose
make                        # GOOSE=path/to/goose if the compiler isn't at ~/.repos/goose/build/goose
make check                  # type-check only
make install                # to ~/.local/bin/ccomp, replacing the C build
```

Needs a built Goose compiler, plus the same libraries and `glslc` as the C version. Settings are compiled in: edit `config.goose` and run `make` again.

### Status

Experimental. `ccomp -l` prints the same output as the C version, and a short live run drew correctly. E-ink, fullscreen unredirect and shaped windows haven't been tried yet. The C version on `main` is the one in daily use.
