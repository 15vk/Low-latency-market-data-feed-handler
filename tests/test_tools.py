"""Tests for the Python tools and the C++/Python cross-checks. Run with `make py-test` (pytest or unittest both work).
Cross-language tests need the C++ binaries (build/mdtool, build/pipeline) and are skipped, with a message, if they are missing."""
import json
import os
import random
import socket
import subprocess
import sys
import tempfile
import unittest
from types import SimpleNamespace

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import alert  # noqa: E402
import mdlib  # noqa: E402
import replay  # noqa: E402

BUILD = os.environ.get("BUILD_DIR", os.path.join(ROOT, "build"))
MDTOOL, PIPELINE = os.path.join(BUILD, "mdtool"), os.path.join(BUILD, "pipeline")


class TestWireFormat(unittest.TestCase):
    def test_roundtrip(self):
        ev = mdlib.generate(5000, seed=2)
        got = []
        for p in mdlib.packetize(ev):
            self.assertLessEqual(len(p), mdlib.MAX_PACKET)
            got += mdlib.parse_packet(p)[1]
        self.assertEqual(got, [e if e[0] == mdlib.TYPE_ADD else (e[0], 0, e[2], 0, e[4]) for e in ev])

    def test_layout_bytes(self):
        p = mdlib.packetize([(mdlib.TYPE_ADD, 1, 77, -5, 0x1122334455667788)], ts0_ns=9)[0]
        self.assertEqual(len(p), 16 + 24)
        self.assertEqual(p[:2], b"\x44\x4d")                                   # magic 0x4D44 little-endian
        self.assertEqual(p[16], 1); self.assertEqual(p[17], 24); self.assertEqual(p[18], 1)
        self.assertEqual(p[20:24], (-5).to_bytes(4, "little", signed=True))
        self.assertEqual(p[24:32], bytes.fromhex("8877665544332211"))

    def test_every_truncation_is_rejected(self):
        p = mdlib.packetize(mdlib.generate(30, seed=1))[0]
        mdlib.parse_packet(p)
        for n in range(len(p)):
            with self.assertRaises(ValueError):
                mdlib.parse_packet(p[:n])

    def test_malformed(self):
        p = bytearray(mdlib.packetize(mdlib.generate(5, seed=1))[0])
        bad_magic = bytes([p[0] ^ 1]) + bytes(p[1:])
        with self.assertRaises(ValueError): mdlib.parse_packet(bad_magic)
        with self.assertRaises(ValueError): mdlib.parse_packet(bytes(p) + b"\x00")          # trailing byte
        q = bytearray(p); q[17] = 0
        with self.assertRaises(ValueError): mdlib.parse_packet(bytes(q))                    # zero length

    def test_capture_file_roundtrip(self):
        pk = mdlib.packetize(mdlib.generate(3000, seed=4))
        with tempfile.TemporaryDirectory() as d:
            f = os.path.join(d, "x.mdf"); mdlib.save_capture(pk, f)
            self.assertEqual(mdlib.load_capture(f), pk)
            open(f, "wb").write(b"NOPE")
            with self.assertRaises(ValueError): mdlib.load_capture(f)


class TestPyBook(unittest.TestCase):
    def test_semantics(self):
        b = mdlib.PyBook(); B, S, A, M, C = mdlib.SIDE_BUY, mdlib.SIDE_SELL, mdlib.TYPE_ADD, mdlib.TYPE_MODIFY, mdlib.TYPE_CANCEL
        b.apply((A, B, 10, 100000, 1)); b.apply((A, S, 5, 100003, 2))
        b.apply((A, B, 0, 100000, 3)); b.apply((A, B, 5, 1, 4)); b.apply((A, B, 5, 100000, 1))   # bad qty, out of range, duplicate
        self.assertEqual(b.rejected, 3)
        b.apply((M, 0, 4, 0, 1)); self.assertEqual(b.lv[B][100000], [4, 1])
        b.apply((M, 0, 0, 0, 1)); self.assertEqual(len(b.orders), 1)                         # modify to 0 == cancel
        b.apply((C, 0, 0, 0, 99)); self.assertEqual(b.rejected, 4)

    def test_valid_stream_has_no_rejects(self):
        b = mdlib.PyBook()
        for e in mdlib.generate(20000, seed=1): b.apply(e)
        self.assertEqual(b.rejected, 0)


@unittest.skipUnless(os.path.exists(MDTOOL), "build/mdtool missing: run `make` first")
class TestCrossLanguage(unittest.TestCase):
    def test_generator_is_byte_identical_to_cpp(self):
        with tempfile.TemporaryDirectory() as d:
            for seed in (1, 7):
                cpp, py = os.path.join(d, "c%d.mdf" % seed), os.path.join(d, "p%d.mdf" % seed)
                subprocess.run([MDTOOL, "gen", "--events", "60000", "--seed", str(seed), "--out", cpp], check=True, capture_output=True)
                mdlib.save_capture(mdlib.packetize(mdlib.generate(60000, seed=seed)), py)
                self.assertEqual(open(cpp, "rb").read(), open(py, "rb").read())

    def test_three_books_agree(self):
        """Independent Python book vs C++ BookV1 vs C++ BookV2: same FNV digest of the final state."""
        with tempfile.TemporaryDirectory() as d:
            f = os.path.join(d, "a.mdf"); mdlib.save_capture(mdlib.packetize(mdlib.generate(150000, seed=11)), f)
            out = json.loads(subprocess.run([MDTOOL, "digest", f], check=True, capture_output=True, text=True).stdout)
            b = mdlib.PyBook()
            for p in mdlib.load_capture(f):
                for m in mdlib.parse_packet(p)[1]: b.apply(m)
            self.assertEqual(out["parse_errors"], 0); self.assertEqual(out["rejected"], 0)
            self.assertEqual(int(out["digest_v1"]), int(out["digest_v2"]))
            self.assertEqual(int(out["digest_v1"]), b.digest())
            self.assertEqual(out["orders"], len(b.orders))


def free_udp_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p


@unittest.skipUnless(os.path.exists(PIPELINE), "build/pipeline missing: run `make` first")
class TestUdpEndToEnd(unittest.TestCase):
    def run_once(self, drop_every):
        with tempfile.TemporaryDirectory() as d:
            cap, out = os.path.join(d, "c.mdf"), os.path.join(d, "r.json")
            packets = mdlib.packetize(mdlib.generate(60000, seed=3)); mdlib.save_capture(packets, cap); port = free_udp_port()
            proc = subprocess.Popen([PIPELINE, "--mode", "udp", "--port", str(port), "--capture", cap, "--out", out, "--idle-ms", "400", "--quiet", "--warmup", "100", "--no-pin"],
                                    stderr=subprocess.PIPE, text=True)
            try:
                line = proc.stderr.readline()                       # "udp: listening on ..." means the socket is bound
                self.assertIn("listening", line)
                st = replay.replay(packets, "127.0.0.1", port, 20000, drop_every=drop_every)
                rc = proc.wait(timeout=30)
            finally:
                if proc.poll() is None: proc.kill()
            return rc, st, json.load(open(out)), len(packets)

    def test_no_loss_final_book_matches(self):
        rc, st, r, n = self.run_once(0)
        self.assertEqual(rc, 0); self.assertEqual(st["sent"], n)
        self.assertEqual(r["counts"]["packets_processed"], n); self.assertEqual(r["counts"]["lost_datagrams_by_seq_gap"], 0)
        self.assertTrue(r["correctness"]["digest_match"])
        self.assertGreater(r["latency"]["wire_age"]["samples"], 0)

    def test_deliberate_drops_are_counted_exactly(self):
        rc, st, r, n = self.run_once(25)
        self.assertEqual(rc, 0)                                     # a mismatch is expected and tolerated when packets were lost
        self.assertEqual(st["skipped"], n // 25)
        trailing = 1 if n % 25 == 0 else 0                          # a loss at the very END of the stream leaves no later packet to reveal the gap
        self.assertEqual(r["counts"]["lost_datagrams_by_seq_gap"], st["skipped"] - trailing)
        self.assertEqual(r["counts"]["packets_processed"], st["sent"])
        self.assertFalse(r["correctness"]["digest_match"])          # the book really is missing those updates


class TestAlert(unittest.TestCase):
    def result(self, p99=5000, p999=9000, mx=20000, lost=0, drops=0):
        h = {"p50_ns": 1000, "p99_ns": p99, "p99_9_ns": p999, "max_ns": mx}
        return {"latency": {"e2e": h}, "counts": {"lost_datagrams_by_seq_gap": lost, "ring_full_drops": drops}}

    def args(self, **kw):
        d = dict(metric="e2e", p99_us=None, p999_us=None, max_us=None, max_drops=None, window=None, window_p99_us=None); d.update(kw); return SimpleNamespace(**d)

    def test_thresholds(self):
        self.assertEqual(alert.check(self.result(), None, self.args(p99_us=10)), [])
        self.assertEqual(len(alert.check(self.result(), None, self.args(p99_us=4))), 1)
        self.assertEqual(len(alert.check(self.result(), None, self.args(p99_us=4, p999_us=5, max_us=10))), 3)

    def test_drops(self):
        self.assertEqual(alert.check(self.result(lost=0), None, self.args(max_drops=0)), [])
        self.assertEqual(len(alert.check(self.result(lost=2, drops=1), None, self.args(max_drops=2))), 1)

    def test_window_catches_a_burst_that_the_global_p99_hides(self):
        vals = [1000] * 9000 + [50000] * 60 + [1000] * 9000                        # 60 slow packets out of 18060: global p99 is fine
        samples = [{"t_us": str(i * 10), "e2e_ns": str(v), "e2e_intended_ns": str(v)} for i, v in enumerate(vals)]
        res = self.result(p99=1000, p999=1000, mx=50000)
        self.assertEqual(alert.check(res, samples, self.args(p99_us=5)), [])
        a = alert.check(res, samples, self.args(window=200, window_p99_us=5))
        self.assertEqual(len(a), 1); self.assertIn("window", a[0])


if __name__ == "__main__":
    unittest.main(verbosity=2)
