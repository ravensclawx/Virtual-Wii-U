#!/usr/bin/env python3
"""Summarize a runner log without printing guest messages or network endpoints."""

import argparse
import math
import re
from collections import Counter
from pathlib import Path


def summarize(lines):
    # Keep the preceding handoff across PERF windows so long gaps aren't lost.
    previous = {}
    gaps = {"TV": [], "DRC": []}
    totals = Counter()
    for line in lines:
        if m := re.search(r"\[FLIP\] (TV|DRC) (\d+) us", line):
            screen, stamp = m[1], int(m[2])
            if screen in previous and stamp >= previous[screen]:
                gaps[screen].append((stamp - previous[screen]) / 1000)
            previous[screen] = stamp
        elif m := re.search(r"\[IOSU\] at .*?SD1 tx=(\d+) rx=(\d+)", line):
            totals["tx"] += int(m[1])
            totals["rx"] += int(m[2])
            totals["sd1"] += 1
        elif m := re.search(r"\[HITCH\] at .*?ARM core (\d+) ms, JIT compile (\d+) ms .*?waiting for GPU thread (\d+) ms", line):
            for key, value in zip(("arm", "ppc", "gpu"), m.groups()):
                totals[key] += int(value)
            totals["slow"] += 1
        elif m := re.search(r"\[HITCH\] (?:pixel|vertex) shader compile ([\d.]+) ms", line):
            totals["shader"] += float(m[1])
        elif m := re.search(r"\[AUDIO\] waiting: .*?ran out (\d+) times, GamePad realigned (\d+) times", line):
            totals["dry"] += int(m[1])
            totals["dropped"] += int(m[2])
        elif m := re.search(r"\[PERF ([\d.]+)s\] speed (\d+)% .*? ([\d.]+) fps", line):
            yield m.groups(), gaps, totals
            gaps = {"TV": [], "DRC": []}
            totals = Counter()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--screen", choices=["TV", "DRC"], default="TV")
    args = parser.parse_args()
    print(f"TV fps, {args.screen} handoff gaps in ms. CPU and GPU timings cover slow samples only.")
    print("end_s speed%   fps     p95     max >33ms slow ARMms PPCjit GPUwait shader   SD1tx   SD1rx  ranout realign")
    with args.log.open(errors="replace") as lines:
        for (end, speed, fps), screens, t in summarize(lines):
            gaps = sorted(screens[args.screen])
            timing = "      -       -     -"
            if gaps:
                p95 = gaps[math.ceil(0.95 * len(gaps)) - 1]
                timing = f"{p95:7.1f} {gaps[-1]:7.1f} {sum(g > 1000 / 30 for g in gaps):5}"
            net = f"{t['tx']:7} {t['rx']:7}" if t["sd1"] else "      -       -"
            print(f"{end:>5} {speed:>6} {fps:>5} {timing} {t['slow']:4} {t['arm']:5} "
                  f"{t['ppc']:6} {t['gpu']:7} {t['shader']:6.1f} {net} "
                  f"{t['dry']:7} {t['dropped']:7}")


if __name__ == "__main__":
    main()
