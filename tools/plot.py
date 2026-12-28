#!/usr/bin/env python3
"""Make all the plots from the JSON/CSV files in a results directory. Missing inputs are skipped (never invented).

  results/pipeline_latency.json + .hist.csv + .samples.csv -> latency_percentiles.png, latency_timeseries.png
  results/co_demo.json + co_demo.hist.csv                  -> coordinated_omission.png
  results/ring.json                                        -> ring.png
  results/book.json                                        -> book.png
  results/queue_ablation.json (list built by the Makefile)  -> queue_ablation.png
"""
import argparse
import csv
import json
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

BLUE, ORANGE, AQUA, INK, MUTED, GRID = "#257de0", "#f47230", "#00b894", "#191919", "#666666", "#e6e6e6"
plt.rcParams.update({"font.size": 10, "axes.edgecolor": MUTED, "axes.labelcolor": INK, "xtick.color": MUTED, "ytick.color": MUTED, "axes.spines.top": False,
                     "axes.spines.right": False, "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.6, "axes.axisbelow": True, "figure.dpi": 130,
                     "axes.titlesize": 11, "axes.titleweight": "bold", "axes.titlelocation": "left", "legend.frameon": False})


def load(path):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def read_hist(path, series):
    """Returns [(upper_ns, count)] for one series of a hist CSV."""
    out = []
    try:
        with open(path) as f:
            for r in csv.DictReader(f):
                if r["series"] == series:
                    out.append((int(r["upper_ns"]), int(r["count"])))
    except OSError:
        return []
    return sorted(out)


def percentile_curve(buckets):
    """x = 1/(1-p) (so 10 = p90, 1000 = p99.9), y = latency ns. HDR-histogram style."""
    total = sum(c for _, c in buckets)
    xs, ys, cum = [], [], 0
    for up, c in buckets:
        cum += c
        frac = cum / total
        if frac < 1.0:
            xs.append(1.0 / (1.0 - frac)); ys.append(up)
    return xs, ys


def style_percentile_axis(ax, maxx):
    ax.set_xscale("log")
    ticks = [t for t in (1, 10, 100, 1000, 10000, 100000, 1000000) if t <= maxx * 1.5]
    ax.set_xticks(ticks); ax.set_xticklabels(["p0", "p90", "p99", "p99.9", "p99.99", "p99.999", "p99.9999"][:len(ticks)])
    ax.set_xlabel("percentile"); ax.set_yscale("log")


def fmt_ns(v):
    return "%.0f ns" % v if v < 1000 else "%.1f us" % (v / 1000.0) if v < 1e6 else "%.2f ms" % (v / 1e6)


def plot_latency(d):
    j = load(os.path.join(d, "pipeline_latency.json"))
    if not j:
        return
    h = os.path.join(d, "pipeline_latency.hist.csv")
    fig, ax = plt.subplots(figsize=(7.2, 4.0))
    xs, ys = percentile_curve(read_hist(h, "e2e")); px, py = percentile_curve(read_hist(h, "proc"))
    if xs:
        ax.plot(xs, ys, color=BLUE, lw=2, label="end-to-end (receive -> book updated)")
    if px:
        ax.plot(px, py, color=AQUA, lw=2, label="processing only (parse + book + signal)")
    ax.legend(loc="upper left", fontsize=8)
    if xs:
        style_percentile_axis(ax, max(xs))
    ax.set_ylabel("latency (ns, log)"); L = j["latency"]["e2e"]
    ax.set_title("Pipeline latency percentiles  |  p50 %s, p99 %s, p99.9 %s" % (fmt_ns(L["p50_ns"]), fmt_ns(L["p99_ns"]), fmt_ns(L["p99_9_ns"])))
    cfg = j["config"]; fig.text(0.01, 0.005, "%s, %d pps, queue=%s book=%s | %s" % (cfg["mode"], cfg["rate_pps"], cfg["queue"], cfg["book"], j["env"]["cpu"]), fontsize=7, color=MUTED)
    fig.tight_layout(rect=(0, 0.02, 1, 1)); fig.savefig(os.path.join(d, "latency_percentiles.png")); plt.close(fig)
    s = os.path.join(d, "pipeline_latency.samples.csv")
    if os.path.exists(s):
        t, v = [], []
        with open(s) as f:
            for r in csv.DictReader(f):
                t.append(int(r["t_us"]) / 1e6); v.append(int(r["e2e_ns"]) / 1000.0)
        if t:
            step = max(1, len(t) // 4000)
            fig, ax = plt.subplots(figsize=(7.2, 3.6)); ax.plot(t[::step], v[::step], ".", ms=2, color=BLUE, alpha=0.5)
            ax.set_yscale("log"); ax.set_xlabel("time since start (s)"); ax.set_ylabel("e2e latency (us, log)"); ax.set_title("Per-packet latency over time (every %d-th packet shown)" % step)
            fig.tight_layout(); fig.savefig(os.path.join(d, "latency_timeseries.png")); plt.close(fig)


def plot_co(d):
    j = load(os.path.join(d, "co_demo.json")); h = os.path.join(d, "co_demo.hist.csv")
    if not j:
        return
    fig, ax = plt.subplots(figsize=(7.2, 4.0))
    a, b = read_hist(h, "e2e"), read_hist(h, "e2e_intended")
    for buckets, color, label in ((a, BLUE, "naive: measured from receive time"), (b, ORANGE, "corrected: measured from INTENDED send time")):
        xs, ys = percentile_curve(buckets)
        if xs:
            ax.plot(xs, ys, color=color, lw=2, label=label)
    if a:
        style_percentile_axis(ax, max(percentile_curve(a)[0] + percentile_curve(b)[0]))
    L1, L2 = j["latency"]["e2e"], j["latency"]["e2e_intended"]
    ax.set_ylabel("latency (ns, log)"); ax.legend(loc="upper left", fontsize=8)
    ax.set_title("Coordinated omission: naive p99 %s vs corrected p99 %s" % (fmt_ns(L1["p99_ns"]), fmt_ns(L2["p99_ns"])))
    c = j["config"]; fig.text(0.01, 0.005, "%d pps, ring %d slots, %d-us stall every %d packets injected in the strategy thread" % (c["rate_pps"], c["ring_slots"], c["stall_us"], c["stall_every"]), fontsize=7, color=MUTED)
    fig.tight_layout(rect=(0, 0.02, 1, 1)); fig.savefig(os.path.join(d, "coordinated_omission.png")); plt.close(fig)


def bars(ax, labels, vals, colors, fmt, log=False):
    ax.barh(range(len(vals)), vals, color=colors, height=0.55)
    ax.set_yticks(range(len(vals))); ax.set_yticklabels(labels); ax.invert_yaxis(); ax.grid(axis="y", visible=False)
    if log:
        ax.set_xscale("log")
    for i, v in enumerate(vals):
        ax.text(v * (1.08 if log else 1.0) + (0 if log else max(vals) * 0.01), i, fmt(v), va="center", fontsize=9, color=INK)
    ax.set_xlim(right=max(vals) * (3.0 if log else 1.25))


def plot_ring(d):
    j = load(os.path.join(d, "ring.json"))
    if not j:
        return
    fig, axs = plt.subplots(1, 2, figsize=(10, 3.6))
    t = j["throughput"]; bars(axs[0], ["lock-free SPSC", "mutex + condvar", "mutex (polling)"], [t["spsc"]["median_mops"], t["condvar"]["median_mops"], t["mutex"]["median_mops"]], [BLUE, ORANGE, ORANGE], lambda v: "%.1f M/s" % v)
    axs[0].set_title("Throughput (64-byte items)"); axs[0].set_xlabel("million items / s (median)")
    h = j["handoff_latency"]; bars(axs[1], ["lock-free SPSC", "mutex (polling)", "mutex + condvar"], [h["spsc"]["p50_ns"], h["mutex"]["p50_ns"], h["condvar"]["p50_ns"]], [BLUE, ORANGE, ORANGE], fmt_ns, log=True)
    axs[1].set_title("One-way hand-off latency, p50"); axs[1].set_xlabel("ns (log)")
    fig.tight_layout(); fig.savefig(os.path.join(d, "ring.png")); plt.close(fig)
    a = j["ablation"]; fig, ax = plt.subplots(figsize=(7.2, 3.2))
    bars(ax, ["naive", "+ padding", "+ cached indices", "+ both"], [a[k]["median_mops"] for k in ("naive", "padding_only", "cached_only", "padding_and_cached")], [ORANGE, ORANGE, ORANGE, BLUE], lambda v: "%.0f M/s" % v)
    ax.set_title("Ring ablation: what each trick is worth (u64 items)"); ax.set_xlabel("million items / s (median)"); fig.tight_layout(); fig.savefig(os.path.join(d, "ring_ablation.png")); plt.close(fig)


def plot_book(d):
    j = load(os.path.join(d, "book.json"))
    if not j:
        return
    fig, axs = plt.subplots(1, 2, figsize=(10, 3.6)); s = j["steady_state_20k_live"]
    bars(axs[0], ["V1 map + unordered_map", "V2 ladder + bitmap + flat hash"], [s["v1_ns_per_op"]["median_ns"], s["v2_ns_per_op"]["median_ns"]], [ORANGE, BLUE], lambda v: "%.1f ns" % v)
    axs[0].set_title("Order book, steady state (20k live orders)"); axs[0].set_xlabel("ns per operation (median)")
    sw = j["live_order_sweep"]; ks = sorted(sw, key=lambda k: int(k.split("_")[1])); xs = [int(k.split("_")[1]) for k in ks]
    axs[1].plot(xs, [sw[k]["v1_ns_per_op"] for k in ks], "-o", color=ORANGE, lw=2, ms=5); axs[1].plot(xs, [sw[k]["v2_ns_per_op"] for k in ks], "-o", color=BLUE, lw=2, ms=5)
    axs[1].text(xs[-2], sw[ks[-2]]["v1_ns_per_op"] * 1.12, "V1", color=INK, ha="center"); axs[1].text(xs[-2], sw[ks[-2]]["v2_ns_per_op"] * 1.4, "V2", color=INK, ha="center")
    axs[1].set_ylim(0, max(sw[k]["v1_ns_per_op"] for k in ks) * 1.15)
    axs[1].set_xscale("log"); axs[1].set_xlabel("live orders"); axs[1].set_ylabel("ns per operation"); axs[1].set_title("ns/op vs working-set size")
    fig.tight_layout(); fig.savefig(os.path.join(d, "book.png")); plt.close(fig)


def plot_queue_ablation(d):
    j = load(os.path.join(d, "queue_ablation.json"))
    if not j:
        return
    fig, ax = plt.subplots(figsize=(7.2, 3.4)); rows = j["rows"]
    bars(ax, [r["label"] for r in rows], [r["mmsgs_per_s"] for r in rows], [BLUE if "SPSC" in r["label"] and "V2" in r["label"] else ORANGE for r in rows], lambda v: "%.1f M msgs/s" % v)
    ax.set_title("Whole pipeline throughput by queue / book (unpaced replay)"); ax.set_xlabel("million messages / s"); fig.tight_layout(); fig.savefig(os.path.join(d, "queue_ablation.png")); plt.close(fig)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("results_dir", nargs="?", default="results")
    a = ap.parse_args()
    for fn in (plot_latency, plot_co, plot_ring, plot_book, plot_queue_ablation):
        fn(a.results_dir)
    print("plots written to %s: %s" % (a.results_dir, ", ".join(sorted(f for f in os.listdir(a.results_dir) if f.endswith(".png")))))


if __name__ == "__main__":
    sys.exit(main())
