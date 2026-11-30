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
