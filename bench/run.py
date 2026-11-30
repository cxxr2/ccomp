#!/usr/bin/env python3
"""Run cbench against each compositor and write results.json.

For every scenario it samples the compositor's CPU time (/proc/PID/stat), GPU time
(amdgpu fdinfo drm-engine-gfx) and RSS, plus the X server's CPU time. The desktop
is switched to an empty i3 workspace while it runs, and ccomp is restarted at the end.
"""
import json, os, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
HOME = os.path.expanduser("~")
COMPS = {
    "ccomp": [os.environ.get("CCOMP", f"{HOME}/.local/bin/ccomp")],
    "picom": ["picom", "--config", f"{HOME}/.config/picom/picom.conf"],
}
SCENARIOS = os.environ.get("SCEN", "idle latency damage small move mapcycle").split()
SECS = float(os.environ.get("SECS", 10))
REPS = int(os.environ.get("REPS", 3))
TCK = os.sysconf("SC_CLK_TCK")


def cpu(pid):
    f = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
    return (int(f[11]) + int(f[12])) / TCK


def gpu(pid):
    seen, ns = set(), 0
    for fd in os.listdir(f"/proc/{pid}/fdinfo"):
        try:
            d = dict(l.split(":", 1) for l in open(f"/proc/{pid}/fdinfo/{fd}") if ":" in l)
        except OSError:
            continue
        cid = d.get("drm-client-id", "").strip()
        if "drm-engine-gfx" in d and cid not in seen:
            seen.add(cid)
            ns += int(d["drm-engine-gfx"].split()[0])
    return ns / 1e9


def rss(pid):
    for l in open(f"/proc/{pid}/status"):
        if l.startswith("VmRSS"):
            return int(l.split()[1]) / 1024


def pidof(name):
    r = subprocess.run(["pgrep", "-x", name], capture_output=True, text=True).stdout.split()
    return int(r[0]) if r else None


def stop_all():
    names = {n for n in COMPS} | {os.path.basename(cmd[0])[:15] for cmd in COMPS.values()}
    for n in names:
        subprocess.run(["pkill", "-x", n])
    for _ in range(50):
        if not any(pidof(n) for n in names):
            break
        time.sleep(0.1)
    time.sleep(1)


def start(name, log):
    p = subprocess.Popen(COMPS[name], stdout=log, stderr=log, stdin=subprocess.DEVNULL, start_new_session=True)
    time.sleep(3)
    if p.poll() is not None:
        sys.exit(f"{name} exited at startup")
    return p.pid


def main():
    xorg = pidof("Xorg")
    results = {"secs": SECS, "reps": REPS, "runs": []}
    subprocess.run(["i3-msg", "-q", "workspace", "bench"])
    log = open(os.path.join(HERE, "compositors.log"), "a")
    try:
        for name in os.environ.get("ONLY", " ".join(COMPS)).split():
            stop_all()
            pid = start(name, log)
            for rep in range(REPS):
                for sc in SCENARIOS:
                    t0, c0, g0, x0 = time.monotonic(), cpu(pid), gpu(pid), cpu(xorg)
                    out = subprocess.run([os.path.join(HERE, "cbench"), sc, str(SECS)], capture_output=True, text=True, check=True).stdout
                    dt = time.monotonic() - t0
                    r = json.loads(out)
                    # the window takes 1.5 s to settle before cbench starts counting; CPU covers the whole run
                    r.update(comp=name, rep=rep, wall=dt, cpu_pct=100 * (cpu(pid) - c0) / dt,
                             gpu_pct=100 * (gpu(pid) - g0) / dt, xorg_cpu_pct=100 * (cpu(xorg) - x0) / dt, rss_mb=rss(pid))
                    print(json.dumps(r), flush=True)
                    results["runs"].append(r)
    finally:
        stop_all()
        subprocess.Popen([f"{HOME}/.local/bin/ccomp"], stdout=open(f"{HOME}/.xsession-errors", "a"), stderr=subprocess.STDOUT,
                         stdin=subprocess.DEVNULL, start_new_session=True)
        subprocess.run(["i3-msg", "-q", "workspace", "back_and_forth"])
    json.dump(results, open(os.path.join(HERE, os.environ.get("OUT", "results.json")), "w"), indent=1)


main()
