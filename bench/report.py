#!/usr/bin/env python3
"""Turn results.json into RESULTS.md and chart.svg (medians over the repetitions)."""
import json, os, statistics as st

HERE = os.path.dirname(os.path.abspath(__file__))
R = json.load(open(os.path.join(HERE, "results.json")))
COMPS = ["ccomp", "picom"]
SC = ["idle", "latency", "damage", "small", "move", "mapcycle"]
COL = {"ccomp": "#2a78d6", "picom": "#e08a2c"}


def med(comp, sc, key):
    v = [r[key] for r in R["runs"] if r["comp"] == comp and r["scenario"] == sc and key in r]
    return st.median(v) if v else None


def fmt(x, d=1):
    return "–" if x is None else f"{x:.{d}f}"


rows = []
for sc in SC:
    for c in COMPS:
        rows.append(f"| {sc} | {c} | {fmt(med(c, sc, 'cpu_pct'))} | {fmt(med(c, sc, 'gpu_pct'))} | "
                    f"{fmt(med(c, sc, 'xorg_cpu_pct'))} | {fmt(med(c, sc, 'fps'))} | {fmt(med(c, sc, 'rss_mb'), 0)} |")
lat = []
for c in COMPS:
    lat.append(f"| {c} | {fmt(med(c, 'latency', 'lat_p50'), 2)} | {fmt(med(c, 'latency', 'lat_mean'), 2)} | "
               f"{fmt(med(c, 'latency', 'lat_p95'), 2)} | {fmt(med(c, 'latency', 'lat_max'), 2)} |")
open(os.path.join(HERE, "table.md"), "w").write(
    "| scenario | compositor | CPU % | GPU % | Xorg CPU % | frames/s | RSS MB |\n|---|---|--:|--:|--:|--:|--:|\n"
    + "\n".join(rows) + "\n\n"
    "Damage → frame on screen, `latency` scenario (ms):\n\n"
    "| compositor | median | mean | p95 | max |\n|---|--:|--:|--:|--:|\n" + "\n".join(lat) + "\n")

# chart: three panels (CPU, GPU, frames/s), grouped bars per scenario
W, PH, PAD, LEFT = 760, 190, 34, 60
panels = [("cpu_pct", "Compositor CPU (% of one core)"), ("gpu_pct", "Compositor GPU time (% busy)"), ("fps", "Frames presented per second")]
H = len(panels) * (PH + PAD + 24) + 40
o = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" font-family="system-ui,sans-serif" font-size="12">',
     f'<rect width="{W}" height="{H}" fill="#ffffff"/>']
lx = LEFT
for c in COMPS:
    o.append(f'<rect x="{lx}" y="12" width="12" height="12" rx="2" fill="{COL[c]}"/><text x="{lx+18}" y="22" fill="#222">{c}</text>')
    lx += 90
y0 = 40
for key, title in panels:
    vals = [med(c, s, key) or 0 for s in SC for c in COMPS]
    raw = max(vals) * 1.1 or 1
    step = next(m * 10 ** e for e in range(-2, 4) for m in (1, 2, 2.5, 5) if m * 10 ** e * 5 >= raw)
    top = step * 5
    o.append(f'<text x="{LEFT}" y="{y0+12}" fill="#222" font-weight="600">{title}</text>')
    base = y0 + 20 + PH
    for i in range(6):
        v = step * i
        yy = base - PH * i / 5
        o.append(f'<line x1="{LEFT}" x2="{W-10}" y1="{yy:.1f}" y2="{yy:.1f}" stroke="#e6e6e6"/>'
                 f'<text x="{LEFT-6}" y="{yy+4:.1f}" text-anchor="end" fill="#666">{v:g}</text>')
    gw = (W - 10 - LEFT) / len(SC)
    bw = gw * 0.32
    for i, s in enumerate(SC):
        gx = LEFT + i * gw + gw / 2
        for j, c in enumerate(COMPS):
            v = med(c, s, key) or 0
            h = PH * v / top
            x = gx - bw - 2 + j * (bw + 4)
            o.append(f'<rect x="{x:.1f}" y="{base-h:.1f}" width="{bw:.1f}" height="{h:.1f}" rx="2" fill="{COL[c]}"/>'
                     f'<text x="{x+bw/2:.1f}" y="{base-h-4:.1f}" text-anchor="middle" fill="#444" font-size="10">{v:.1f}</text>')
        o.append(f'<text x="{gx:.1f}" y="{base+15}" text-anchor="middle" fill="#222">{s}</text>')
    y0 = base + PAD
o.append("</svg>")
open(os.path.join(HERE, "chart.svg"), "w").write("\n".join(o))
print(open(os.path.join(HERE, "table.md")).read())
