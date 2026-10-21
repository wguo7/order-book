#!/usr/bin/env python3
"""Summarize every saved pipeline run: per queue, thread count and offered
rate, the range of each percentile across runs and the p99 of each run.

  python3 scripts/summarize_pipeline.py                   # macOS runs in results/
  python3 scripts/summarize_pipeline.py results/linux linux_  # Linux runs
"""
import collections
import glob
import re
import sys

DIR = sys.argv[1] if len(sys.argv) > 1 else "results"
PREFIX = sys.argv[2] if len(sys.argv) > 2 else ""

LINE = re.compile(r"(\d) thr, (\S+) msgs/s offered.*p50 (\d+) ns\s+p90 (\d+)\s+p99 (\d+)\s+p99.9 (\d+)\s+p99.99 (\d+)")
SAT = re.compile(r"(\d) thr, max \(([\d.]+)M")


def us(ns):
    return f"{ns / 1000:.2f}" if ns < 10_000 else f"{ns / 1000:.0f}"


for queue, pattern in [("lock-free ring", f"{DIR}/{PREFIX}bench_pipeline-run*.txt"),
                       ("mutex queue", f"{DIR}/{PREFIX}bench_pipeline_mutex-run*.txt")]:
    files = sorted(glob.glob(pattern))
    lat, sat = collections.defaultdict(list), collections.defaultdict(list)
    for f in files:
        for line in open(f):
            if m := LINE.match(line):
                lat[(int(m[1]), int(m[2][:-1]))].append([int(x) for x in m.groups()[2:]])
            elif m := SAT.match(line):
                sat[int(m[1])].append(float(m[2]))
    print(f"{queue}, {len(files)} runs; microseconds, min to max across runs")
    print(f"  {'threads':>7} {'offered':>8} {'p50':>11} {'p99':>13} {'p99.9':>13}   p99 of each run")
    for (t, rate), runs in sorted(lat.items()):
        col = list(zip(*runs))
        rng = lambda i: f"{us(min(col[i]))}-{us(max(col[i]))}"
        print(f"  {t:>7} {str(rate) + 'K/s':>8} {rng(0):>11} {rng(2):>13} {rng(3):>13}   {', '.join(us(x) for x in col[2])}")
    for t, v in sorted(sat.items()):
        print(f"  {t} threads, saturation throughput {min(v)}-{max(v)} M msgs/s")
