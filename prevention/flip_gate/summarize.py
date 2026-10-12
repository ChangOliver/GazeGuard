#!/usr/bin/env python3
"""Summarise /proc/flip_gate_samples: how long each flip was held, and where
the time went.  Usage: ./summarize.py [samples-file]   (default: live /proc)

The samples accumulate across runs while the module stays loaded, so they are
split into runs wherever no flip happened for SESSION_GAP_S seconds, and each
run is reported separately."""
import sys
from collections import Counter

SESSION_GAP_S = 20
BUSY_GAP_MS = 100          # flips closer than this count as "playing", not idle

path = sys.argv[1] if len(sys.argv) > 1 else "/proc/flip_gate_samples"
rows = []
with open(path) as fh:
    for line in fh:
        if line.startswith("#") or not line.strip():
            continue
        f = line.split()
        if len(f) == 10:            # files from the first version: no throttle columns
            seq, t, ren, cop, ver, flip, tot, out, flags, ret = f
            pace, counted, t_rel = 0, 0, 0
        else:
            seq, t, ren, cop, ver, pace, flip, tot, out, flags, counted, t_rel, ret = f
        rows.append(dict(t=int(t), ren=int(ren), cop=int(cop), ver=int(ver),
                         pace=int(pace), tot=int(tot), out=out, flags=int(flags),
                         counted=int(counted), t_rel=int(t_rel), ret=int(ret)))
if not rows:
    sys.exit("no samples")

def is_unv(r):
    return r["out"] not in ("ok", "detached")

def q(xs, p):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(p * len(xs)))] / 1000

runs = [[rows[0]]]
for prev, cur in zip(rows, rows[1:]):
    if cur["t"] - prev["t"] > SESSION_GAP_S * 1e9:
        runs.append([])
    runs[-1].append(cur)

for n, run in enumerate(runs, 1):
    span = (run[-1]["t"] - run[0]["t"]) / 1e9
    busy = [(b, (b["t"] - a["t"]) / 1e6) for a, b in zip(run, run[1:])
            if b["t"] - a["t"] < BUSY_GAP_MS * 1e6]
    busy_s = sum(g for _, g in busy) / 1000
    print(f"=== run {n} of {len(runs)}: {len(run)} flips over {span:.1f} s")
    if busy_s > 0:
        full = sum(1 for _, g in busy if round(g / 16.667) <= 1)
        print(f"while playing  : {len(busy)} flips in {busy_s:.1f} s ({len(busy) / busy_s:.1f} flips/s),"
              f" {100 * full / len(busy):.0f}% one refresh apart")
    print("outcomes       : " + " ".join(f"{k}={v}" for k, v in Counter(r["out"] for r in run).most_common()))
    print(f"risk frames    : {sum(1 for r in run if r['flags'] & 4)}")
    failed = sum(r["ret"] != 0 for r in run)
    if failed:
        print(f"flip ioctl errors: {failed}")
    gated = [r for r in run if r["out"] in ("ok", "late")]
    if gated:
        ok = sum(r["out"] == "ok" for r in gated)
        print(f"checked in time: {ok} of {len(gated)} gated flips ({100 * ok / len(gated):.1f}%)")
        print("time each checked flip was held (ms):")
        for name, key in [("wait for render", "ren"), ("detile + copy", "cop"),
                          ("detector verdict", "ver"), ("total hold (incl. flip)", "tot")]:
            xs = [r[key] for r in gated]
            print(f"  {name:<24} p50 {q(xs, .5):7.2f}   p95 {q(xs, .95):7.2f}   max {max(xs) / 1000:7.2f}")
    counted = [r for r in run if r["counted"]]
    if counted:
        paced = [r["pace"] for r in counted if r["pace"] > 0]
        print(f"throttle       : {len(counted)} frames counted as transitions,"
              f" {sum(is_unv(r) for r in counted)} of them unverified;"
              f" {len(paced)} held back"
              + (f" (p50 {q(paced, .5):.0f} ms, max {max(paced) / 1000:.0f} ms)" if paced else ""))
        # The guarantee, checked on the data. A frame reaches the screen at the
        # vblank after it is let go, so on screen two releases can come up to
        # one refresh closer; the second figure allows for that.
        rel = sorted(r["t_rel"] for r in counted)
        for label, win in [("by release time", 1.0), ("allowing one refresh on screen", 1.0 + 1 / 60)]:
            worst, j = 0, 0
            for i, t in enumerate(rel):
                while t - rel[j] > win * 1e9:
                    j += 1
                worst = max(worst, i - j + 1)
            print(f"  most transitions in any 1 s, {label:<31}: {worst}"
                  + ("  OK" if worst <= 6 else "  EXCEEDS 6"))
        if len(rel) > 1:
            print(f"  smallest gap between transitions let go: {min(b - a for a, b in zip(rel, rel[1:])) / 1e6:.1f} ms")
    print()
