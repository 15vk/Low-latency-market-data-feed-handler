#!/usr/bin/env python3
"""Generate a synthetic market-data capture (MDF1). Identical, byte for byte, to `build/mdtool gen` for the same seed."""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mdlib  # noqa: E402


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--events", type=int, default=200000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--out", required=True)
    ap.add_argument("--max-msgs", type=int, default=12, help="messages per packet")
    a = ap.parse_args()
    pk = mdlib.packetize(mdlib.generate(a.events, seed=a.seed), max_msgs=a.max_msgs)
    mdlib.save_capture(pk, a.out)
    print("wrote %s: %d packets, %d messages, %.2f MB" % (a.out, len(pk), a.events, sum(map(len, pk)) / 1e6))


if __name__ == "__main__":
    main()
