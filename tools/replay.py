#!/usr/bin/env python3
"""Replay a capture to the pipeline over UDP at a fixed packet rate.

The header timestamp of every packet is rewritten to its INTENDED send time (wall clock). The pipeline then reports `wire_age`
= receive time - intended send time, so a sender that falls behind schedule shows up as latency instead of being hidden
(coordinated omission). The sender's own lateness is measured and reported too.

  --drop-every N   deliberately skip every Nth packet (not sent): the pipeline must report exactly that many sequence gaps.
"""
import argparse
import json
import os
import socket
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mdlib  # noqa: E402


def replay(packets, host, port, rate, drop_every=0, rewrite_ts=True, sock=None):
    s = sock or socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
    addr = (host, port)
    interval = 1e9 / rate if rate > 0 else 0.0
    pc, wall = time.perf_counter_ns, time.time_ns
    t0_pc = pc() + 20_000_000                    # start in 20 ms
    t0_wall = wall() + 20_000_000                # wall-clock time that corresponds to t0_pc
    late, sent, dropped = [], 0, 0
    buf = bytearray(mdlib.MAX_PACKET)
    pack_into = struct.pack_into
    for i, p in enumerate(packets):
        intended = t0_pc + int(i * interval)
        if rate > 0:
            while True:
                rem = intended - pc()
                if rem <= 0:
                    break
                if rem > 200_000:
                    time.sleep((rem - 150_000) / 1e9)        # coarse sleep, then spin the last ~150 us
        if drop_every and (i + 1) % drop_every == 0:
            dropped += 1
            continue
        n = len(p)
        buf[:n] = p
        if rewrite_ts:
            pack_into("<Q", buf, 8, t0_wall + int(i * interval))
        s.sendto(memoryview(buf)[:n], addr)
        sent += 1
        late.append(pc() - intended)
    elapsed = (pc() - t0_pc) / 1e9
    late.sort()
    pct = lambda q: late[min(len(late) - 1, int(q * len(late)))] / 1000.0 if late else 0.0
    return {"sent": sent, "skipped": dropped, "elapsed_s": elapsed, "achieved_pps": sent / elapsed if elapsed > 0 else 0.0,
            "target_pps": rate, "sender_lateness_us": {"p50": pct(0.5), "p99": pct(0.99), "p99_9": pct(0.999), "max": (late[-1] / 1000.0 if late else 0.0)}}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("capture")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=9000)
    ap.add_argument("--rate", type=float, default=50000, help="packets per second (0 = as fast as possible)")
    ap.add_argument("--drop-every", type=int, default=0)
    ap.add_argument("--no-ts", action="store_true", help="keep the capture's original header timestamps")
    ap.add_argument("--stats", help="write sender statistics as JSON")
    a = ap.parse_args()
    st = replay(mdlib.load_capture(a.capture), a.host, a.port, a.rate, a.drop_every, not a.no_ts)
    print("replay: sent %(sent)d packets (skipped %(skipped)d) in %(elapsed_s).2f s = %(achieved_pps).0f pps (target %(target_pps).0f); "
          "sender lateness p50 %(p50).1f us, p99 %(p99).1f us, max %(max).1f us" % dict(st, **st["sender_lateness_us"]))
    if a.stats:
        with open(a.stats, "w") as f:
            json.dump(st, f, indent=1)


if __name__ == "__main__":
    main()
