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
