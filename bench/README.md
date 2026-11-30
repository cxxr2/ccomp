# ccomp vs picom

Both compositors were run on the same desktop with the same synthetic load, one after the other. Each scenario ran for 10 s and was repeated 3 times; the tables show the median of the 3.

![CPU, GPU and frames per second for ccomp and picom](chart.svg)

## Setup

- AMD Ryzen 7 5800X3D, Radeon RX 9060 XT (RADV), Mesa 26.2.8, Linux 7.2.15_1, Xorg + amdgpu driver, i3
- One 2560×1080 screen at 75 Hz
- **ccomp** with the Damage and WSI fixes below, FIFO (vsync) Vulkan swapchain, with my config: rounded corners, shadows, dimming, animations, blur behind see-through terminals, bloom and gradient borders
- **picom** v13 (`picom-13_3`), GLX backend, vsync on, use-damage on, a config with matching effects: 12 px corners, shadows, dual-Kawase blur, fading, open/close/geometry animations, inactive dim ([picom.conf](picom.conf))
- Run on an empty i3 workspace, so only the bar and the test windows were on screen. The first run (below) had more going on in the background, so its idle and frames/s figures are higher for both compositors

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
| idle | ccomp | 0.0 | 0.0 | 0.2 | 0.6 | 64 |
| idle | picom | 0.0 | 0.0 | 0.1 | 0.5 | 100 |
| latency | ccomp | 0.2 | 0.1 | 0.4 | 10.5 | 64 |
| latency | picom | 0.5 | 0.1 | 0.6 | 10.5 | 100 |
| damage | ccomp | 1.1 | 0.4 | 2.1 | 74.9 | 64 |
| damage | picom | 2.3 | 1.2 | 2.1 | 74.9 | 100 |
| small | ccomp | 1.6 | 1.0 | 3.9 | 74.9 | 64 |
| small | picom | 3.1 | 1.6 | 3.7 | 75.0 | 100 |
| move | ccomp | 1.1 | 1.3 | 1.4 | 75.0 | 64 |
| move | picom | 2.3 | 1.5 | 1.7 | 74.9 | 100 |
| mapcycle | ccomp | 0.2 | 0.3 | 0.7 | 6.1 | 64 |
| mapcycle | picom | 2.1 | 1.8 | 1.3 | 67.6 | 100 |

Damage → frame on screen, `latency` scenario (ms):

| compositor | median | mean | p95 | max |
|---|--:|--:|--:|--:|
| ccomp | 9.76 | 9.65 | 16.67 | 16.75 |
| picom | 11.15 | 8.41 | 12.19 | 12.72 |

## What it shows

- **Under load** (full-window redraws, a moving window, many small changes) both keep up with the 75 Hz screen. ccomp uses about half the CPU of picom and less GPU time.
- **Idle** both draw nothing (well under one frame a second for the bar's clock).
- **Memory**: ccomp ~64 MB RSS, picom ~100 MB.
- **Latency** (damage made → frame on screen): ccomp median ~9.8 ms, picom ~11.2 ms, both within one or two 13.3 ms refreshes. ccomp's p95 is higher (16.7 ms) because a change that just misses a vblank waits for the next one.
- **mapcycle** isn't a like-for-like comparison: the test windows are override-redirect popups, which ccomp shows and hides without animating, while picom runs its open/close animations on them (hence ~68 frames/s against ~6).

## Fixed by this benchmark

The first run (commit e2a65c1, kept in [results-before.json](results-before.json)) found that with many small changes **Xorg used ~24% CPU under ccomp** against ~5% under picom. Two changes fixed it:

1. ccomp asked for Damage events at `RAW_RECTANGLES` level, so the X server sent an event for every rectangle drawn (~7,700 a second in the `small` scenario). It now asks for `NON_EMPTY` (one event when a window starts changing), and once a frame takes the changed region out with `DamageSubtract`, copying through it as the GC clip and fetching it to know what to redraw. The subtract and the copy go to the X server in the same batch of requests, so nothing drawn in between is lost.
2. That exposed an older bug: Mesa's Vulkan WSI reads Present events from the surface's xcb connection on a thread of its own. Because it shared ccomp's connection, that thread pulled ccomp's Damage events into xcb's queue while the main loop slept in `poll()`, so an update waited a frame or two (40–60 frames/s instead of 75). The raw event flood had been hiding it. Vulkan now gets its own connection.

ccomp before → after, same machine:

| scenario | ccomp CPU % | Xorg CPU % | frames/s |
|---|--:|--:|--:|
| damage | 1.3 → 1.1 | 3.3 → 2.1 | 75 → 75 |
| small | 4.6 → 1.6 | 23.9 → 3.9 | 75 → 75 |
| move | 1.4 → 1.1 | 2.6 → 1.4 | 75 → 75 |

## Reproduce

```sh
cd bench
gcc -O2 -o cbench cbench.c $(pkg-config --cflags --libs xcb xcb-present xcb-composite) -lm
python3 run.py      # switches to an empty i3 workspace, runs ccomp then picom, restarts ccomp
# SECS= REPS= SCEN="damage small" ONLY=ccomp CCOMP=../ccomp OUT=new.json to narrow it down
python3 report.py   # results.json → table.md + chart.svg
```

`run.py` expects ccomp in `~/.local/bin` and a picom config in `~/.config/picom/picom.conf`.
