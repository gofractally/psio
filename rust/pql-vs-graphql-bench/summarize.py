#!/usr/bin/env python3
"""Summarizes the files run.sh wrote: per measurement, the minimum over the
runs of each run's minimum batch, the median over the runs of each run's
median batch, and the largest batch seen (ns per call).

    python3 summarize.py <OUT directory>
"""
import glob, os, statistics, sys

out = sys.argv[1]
runners = ["native", "psitest", "wasmtime"]
times, order, sizes, checks, load = {}, [], {}, {}, {}
for runner in runners:
    for path in sorted(glob.glob(os.path.join(out, f"{runner}-*.tsv"))):
        for line in open(path):
            f = line.rstrip("\n").split("\t")
            if f[0] == "T":
                key = (f[1], f[2])
                if key not in order:
                    order.append(key)
                times.setdefault(key, {}).setdefault(runner, []).append((float(f[3]), float(f[4]), float(f[5])))
            elif f[0] == "S":
                sizes.setdefault((f[1], f[2]), set()).add((runner, f[3]))
            elif f[0] == "C":
                checks.setdefault(runner, []).append(f[3])
            elif f[0] == "U":
                load.setdefault(runner, []).append(f"{os.path.basename(path)} {f[1]}: {f[2].split('load averages:')[-1].strip()}")

for runner in runners:
    if runner in checks:
        ok = sum(1 for c in checks[runner] if c == "ok")
        print(f"checks, {runner}: {ok} of {len(checks[runner])} ok over {len(glob.glob(os.path.join(out, runner + '-*.tsv')))} runs")
print()
for runner in runners:
    for entry in load.get(runner, []):
        print("load", entry)
print()
print("sizes (bytes)")
for (case, what), seen in sizes.items():
    values = {v for _, v in seen}
    print(f"{case}\t{what}\t{'/'.join(sorted(values))}{'' if len(values) == 1 else '  DIFFER BETWEEN RUNNERS'}")
print()
print("ns per call: min of run minimums | median of run medians | largest batch")
print("case\twhat\t" + "\t".join(r for r in runners if any(r in t for t in times.values())))
for key in order:
    cells = []
    for runner in runners:
        runs = times[key].get(runner)
        if runs:
            cells.append(f"{min(r[0] for r in runs):.0f} | {statistics.median(r[1] for r in runs):.0f} | {max(r[2] for r in runs):.0f}")
    print(f"{key[0]}\t{key[1]}\t" + "\t".join(cells))
