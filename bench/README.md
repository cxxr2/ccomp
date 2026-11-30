# ccomp vs picom

Both compositors were run on the same desktop with the same synthetic load, one after the other. Each scenario ran for 10 s and was repeated 3 times; the tables show the median of the 3.

![CPU, GPU and frames per second for ccomp and picom](chart.svg)

## Setup

- AMD Ryzen 7 5800X3D, Radeon RX 9060 XT (RADV), Mesa 26.2.8, Linux 7.2.15_1, Xorg + amdgpu driver, i3
- One 2560×1080 screen at 75 Hz
- **ccomp** at commit a80ecc7, FIFO (vsync) Vulkan swapchain, with my config: rounded corners, shadows, dimming, animations, blur behind see-through terminals, bloom and gradient borders
- **picom** v13 (`picom-13_3`), GLX backend, vsync on, use-damage on, a config with matching effects: 12 px corners, shadows, dual-Kawase blur, fading, open/close/geometry animations, inactive dim ([picom.conf](picom.conf))
- Run on an empty i3 workspace, so only the bar and the test windows were on screen

## Scenarios

[`cbench.c`](cbench.c) creates override-redirect windows, so the window manager stays out of it:

| scenario | load |
|---|---|
| idle | nothing; only the bar's own updates |
| latency | 1280×720 window recoloured 10 times a second |
| damage | 1280×720 window recoloured 120 times a second (faster than the screen) |
| small | 64 scattered 32×32 squares recoloured 120 times a second |
| move | 640×480 window moved around a circle 120 times a second |
| mapcycle | an 800×600 window mapped every 400 ms and unmapped 200 ms later (open/close animations) |

**Frames** are counted from `PresentCompleteNotify` events on the Composite overlay window, which is where both compositors present. So the count is the frames that actually reached the screen. [`run.py`](run.py) samples the compositor's CPU time (`/proc/PID/stat`), its GPU time (amdgpu `drm-engine-gfx` in fdinfo) and RSS, plus Xorg's CPU time. CPU and GPU figures are a percentage of one core or of the GPU, averaged over the whole run (including a 1.5 s settle).

## Results

| scenario | compositor | CPU % | GPU % | Xorg CPU % | frames/s | RSS MB |
|---|---|--:|--:|--:|--:|--:|
| idle | ccomp | 0.2 | 0.1 | 1.0 | 2.9 | 64 |
| idle | picom | 2.3 | 2.2 | 2.9 | 71.5 | 104 |
| latency | ccomp | 0.6 | 0.5 | 2.5 | 26.8 | 64 |
| latency | picom | 2.1 | 1.9 | 2.8 | 55.0 | 104 |
| damage | ccomp | 1.3 | 0.9 | 3.3 | 74.9 | 64 |
| damage | picom | 3.1 | 2.6 | 3.7 | 75.0 | 104 |
| small | ccomp | 4.6 | 1.4 | 23.9 | 74.8 | 64 |
| small | picom | 4.1 | 2.9 | 5.0 | 75.0 | 104 |
| move | ccomp | 1.4 | 1.4 | 2.6 | 74.9 | 64 |
| move | picom | 3.0 | 3.0 | 3.0 | 75.0 | 104 |
| mapcycle | ccomp | 0.9 | 0.7 | 2.1 | 42.0 | 64 |
| mapcycle | picom | 2.9 | 2.9 | 3.0 | 74.8 | 104 |

Damage → frame on screen, `latency` scenario (ms):

| compositor | median | mean | p95 | max |
|---|--:|--:|--:|--:|
| ccomp | 10.59 | 8.05 | 11.54 | 13.16 |
| picom | 7.35 | 5.78 | 9.55 | 9.65 |

## What it shows

- **Idle**: ccomp only draws when something changed (about 3 frames/s for the bar). picom presented ~72 frames/s with only the bar on screen, i.e. it repainted on nearly every vblank, costing ~2% CPU and ~2% GPU for nothing.
- **Under load** (damage, move) both keep up with the 75 Hz screen. ccomp uses about half the CPU and a third of the GPU time.
- **Many small damage rectangles** (small) is ccomp's weak spot: the compositor itself is level with picom, but **Xorg uses ~24% CPU under ccomp against ~5% under picom**. ccomp makes the X server do much more work per damage rectangle; this is worth fixing.
- **Memory**: ccomp ~64 MB RSS, picom ~104 MB.
- **Latency** (damage made → frame on screen): ccomp median ~10.6 ms, picom ~7.4 ms. Both are within one 13.3 ms refresh. The picom figure is flattering, though: it was presenting continuously, so the "next frame after the damage" was often one already in flight that didn't contain the change. ccomp was otherwise idle, so its figure is the real time to a frame that includes the change.
- **mapcycle** frames/s for ccomp (42) is lower because it only draws while an animation is running. picom stayed at 75.

## Reproduce

```sh
cd bench
gcc -O2 -o cbench cbench.c $(pkg-config --cflags --libs xcb xcb-present xcb-composite) -lm
python3 run.py      # switches to an empty i3 workspace, runs ccomp then picom, restarts ccomp; SECS= REPS= to change
python3 report.py   # results.json → table.md + chart.svg
```

`run.py` expects ccomp in `~/.local/bin` and a picom config in `~/.config/picom/picom.conf`.
