#!/usr/bin/env python3
"""Latency / drop alert. Reads the pipeline's JSON result (and optionally its per-packet samples CSV) and exits 2 if a rule is violated.

Rules (all optional, set with flags):
  --p99-us X       overall e2e p99 above X microseconds
  --p999-us X      overall e2e p99.9 above X microseconds
  --max-us X       worst single packet above X microseconds
  --max-drops N    lost datagrams (sequence gaps) + ring-full drops above N
  --window N --window-p99-us X   (needs --samples) any sliding window of N packets whose p99 exceeds X: catches bursts that a whole-run
                                 percentile averages away. Prints the first offending window with its time offset.
Exit codes: 0 ok, 2 alert fired, 1 bad input.
"""
import argparse
import csv
import json
import sys


def pct(sorted_vals, q):
    if not sorted_vals:
        return 0
    return sorted_vals[min(len(sorted_vals) - 1, int(q * len(sorted_vals)))]


def check(result, samples, a):
    alerts = []
    lat = result["latency"][a.metric]
    for name, key, limit in (("p99", "p99_ns", a.p99_us), ("p99.9", "p99_9_ns", a.p999_us), ("max", "max_ns", a.max_us)):
        if limit is not None and lat[key] / 1000.0 > limit:
            alerts.append("%s %s = %.1f us exceeds %.1f us" % (a.metric, name, lat[key] / 1000.0, limit))
    if a.max_drops is not None:
        c = result["counts"]
        drops = c["lost_datagrams_by_seq_gap"] + c["ring_full_drops"]
        if drops > a.max_drops:
            alerts.append("%d dropped/lost packets (seq gaps %d + ring-full drops %d) exceed %d" % (drops, c["lost_datagrams_by_seq_gap"], c["ring_full_drops"], a.max_drops))
    if a.window and a.window_p99_us is not None:
        if not samples:
            alerts.append("window rule needs --samples")
        else:
            col = "e2e_ns" if a.metric == "e2e" else "e2e_intended_ns"
            vals = [int(r[col]) for r in samples]
            n, step = a.window, max(1, a.window // 4)
            for i in range(0, max(1, len(vals) - n + 1), step):
                w = sorted(vals[i:i + n])
                if pct(w, 0.99) / 1000.0 > a.window_p99_us:
                    alerts.append("window of %d packets starting at #%d (t=%.3f s) has p99 %.1f us > %.1f us" % (n, i, int(samples[i]["t_us"]) / 1e6, pct(w, 0.99) / 1000.0, a.window_p99_us))
                    break
    return alerts


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("result_json")
    ap.add_argument("--samples")
    ap.add_argument("--metric", choices=["e2e", "e2e_intended", "queue", "proc"], default="e2e")
    ap.add_argument("--p99-us", type=float)
    ap.add_argument("--p999-us", type=float)
    ap.add_argument("--max-us", type=float)
    ap.add_argument("--max-drops", type=int)
    ap.add_argument("--window", type=int)
    ap.add_argument("--window-p99-us", type=float)
    a = ap.parse_args()
    try:
        result = json.load(open(a.result_json))
        samples = list(csv.DictReader(open(a.samples))) if a.samples else None
    except (OSError, ValueError, KeyError) as e:
        print("alert: bad input: %s" % e, file=sys.stderr)
        return 1
    alerts = check(result, samples, a)
    lat = result["latency"][a.metric]
    print("alert: %s p50 %.1f us, p99 %.1f us, p99.9 %.1f us, max %.1f us | lost %d" % (a.metric, lat["p50_ns"] / 1e3, lat["p99_ns"] / 1e3, lat["p99_9_ns"] / 1e3, lat["max_ns"] / 1e3, result["counts"]["lost_datagrams_by_seq_gap"]))
    for m in alerts:
        print("ALERT: " + m)
    print("alert: %s" % ("FIRED (%d)" % len(alerts) if alerts else "ok"))
    return 2 if alerts else 0


if __name__ == "__main__":
    sys.exit(main())
