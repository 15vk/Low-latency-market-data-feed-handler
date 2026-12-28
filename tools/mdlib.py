"""mdlib.py - Python side of the market-data wire format (mirrors include/feed.hpp, include/workload.hpp, include/order_book.hpp).

Everything here is deliberately independent of the C++ code, so that tests can compare the two:
  * generate() reproduces the C++ synthetic workload bit for bit (same SplitMix64 stream)
  * PyBook is a plain dict-based order book; digest() is the same FNV-1a fold as ob::digest() in C++
"""
import struct

MAGIC, VERSION, HEADER = 0x4D44, 1, 16
TYPE_ADD, TYPE_MODIFY, TYPE_CANCEL = 1, 2, 3
SIDE_BUY, SIDE_SELL = 0, 1
MAX_PACKET = 1472
DEFAULT_MID, DEFAULT_LEVELS = 100000, 4096
DEFAULT_BASE = DEFAULT_MID - DEFAULT_LEVELS // 2
M64 = (1 << 64) - 1

_HDR = struct.Struct("<HBBIQ")        # magic, version, count, seq, ts_ns            (16 bytes)
_ADD = struct.Struct("<BBBxiQI4x")    # type, len, side, pad, price, order_id, qty   (24 bytes)
_MOD = struct.Struct("<BBxxIQ")       # type, len, pad, new_qty, order_id            (16 bytes)
_CAN = struct.Struct("<BB6xQ")        # type, len, pad, order_id                     (16 bytes)
assert (_HDR.size, _ADD.size, _MOD.size, _CAN.size) == (16, 24, 16, 16)


class SplitMix64:
    def __init__(self, seed):
        self.s = seed & M64

    def next(self):
        self.s = (self.s + 0x9E3779B97F4A7C15) & M64
        z = self.s
        z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & M64
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & M64
        return z ^ (z >> 31)

    def below(self, n):
        return ((self.next() >> 32) * n) >> 32

    def uniform(self):
        return (self.next() >> 11) * (1.0 / 9007199254740992.0)


def mix64(z):
    z &= M64
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & M64
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & M64
    return z ^ (z >> 31)


def generate(n, seed=1, mid=DEFAULT_MID, levels=DEFAULT_LEVELS, target_live=20000,
             p_add_below=0.55, p_add_above=0.35, p_cancel_of_rest=0.6, tick_decay=0.12):
    """Same stream as wl::generate(). Event = (type, side, qty, price, order_id)."""
    rng = SplitMix64(seed)
    ev, live, counter, maxd = [], [], 0, levels // 2 - 2
    for _ in range(n):
        pa = p_add_below if len(live) < target_live else p_add_above
        if not live or rng.uniform() < pa:
            d = 1
            while d < maxd and rng.uniform() > tick_decay:
                d += 1
            buy = (rng.next() & 1) == 1
            price = mid - d if buy else mid + d
            counter += 1
            oid = mix64(counter + (seed << 40))
            ev.append((TYPE_ADD, SIDE_BUY if buy else SIDE_SELL, 1 + rng.below(500), price, oid))
            live.append(oid)
        else:
            k = rng.below(len(live))
            oid = live[k]
            if rng.uniform() < p_cancel_of_rest:
                ev.append((TYPE_CANCEL, 0, 0, 0, oid))
                live[k] = live[-1]
                live.pop()
            else:
                ev.append((TYPE_MODIFY, 0, 1 + rng.below(500), 0, oid))
    return ev


def packetize(events, max_msgs=12, ts0_ns=0, ts_step_ns=1000):
    """List of packet byte strings, same layout and header values as wl::packetize()."""
    packets, i, seq = [], 0, 1
    while i < len(events):
        body, count = bytearray(), 0
        while i < len(events) and count < max_msgs:
            t, side, qty, price, oid = events[i]
            if t == TYPE_ADD:
                m = _ADD.pack(TYPE_ADD, 24, side, price, oid, qty)
            elif t == TYPE_MODIFY:
                m = _MOD.pack(TYPE_MODIFY, 16, qty, oid)
            else:
                m = _CAN.pack(TYPE_CANCEL, 16, oid)
            if HEADER + len(body) + len(m) > MAX_PACKET:
                break
            body += m
            count += 1
            i += 1
        packets.append(_HDR.pack(MAGIC, VERSION, count, seq, ts0_ns + (seq - 1) * ts_step_ns) + bytes(body))
        seq += 1
    return packets


def save_capture(packets, path):
    with open(path, "wb") as f:
        f.write(b"MDF1")
        for p in packets:
            f.write(struct.pack("<H", len(p)))
            f.write(p)


def load_capture(path):
    with open(path, "rb") as f:
        if f.read(4) != b"MDF1":
            raise ValueError("not an MDF1 capture: " + path)
        out = []
        while True:
            h = f.read(2)
            if not h:
                break
            (n,) = struct.unpack("<H", h)
            if n < HEADER or n > MAX_PACKET:
                raise ValueError("bad packet length %d" % n)
            p = f.read(n)
            if len(p) != n:
                raise ValueError("truncated capture")
            out.append(p)
        return out


def parse_packet(p):
    """Strict parser (same rules as feed::parse). Returns (header dict, [message tuples]); raises ValueError on a malformed packet."""
    if len(p) < HEADER:
        raise ValueError("too short")
    magic, ver, count, seq, ts = _HDR.unpack_from(p, 0)
    if magic != MAGIC:
        raise ValueError("bad magic")
    if ver != VERSION:
        raise ValueError("bad version")
    off, msgs = HEADER, []
    for _ in range(count):
        if len(p) - off < 2:
            raise ValueError("truncated")
        t, ln = p[off], p[off + 1]
        if ln < 2 or ln > len(p) - off:
            raise ValueError("bad length")
        if t == TYPE_ADD and ln == 24:
            _, _, side, price, oid, qty = _ADD.unpack_from(p, off)
            msgs.append((TYPE_ADD, side, qty, price, oid))
        elif t == TYPE_MODIFY and ln == 16:
            _, _, qty, oid = _MOD.unpack_from(p, off)
            msgs.append((TYPE_MODIFY, 0, qty, 0, oid))
        elif t == TYPE_CANCEL and ln == 16:
            _, _, oid = _CAN.unpack_from(p, off)
            msgs.append((TYPE_CANCEL, 0, 0, 0, oid))
        elif t in (TYPE_ADD, TYPE_MODIFY, TYPE_CANCEL):
            raise ValueError("bad length for known type")
        off += ln
    if off != len(p):
        raise ValueError("trailing bytes")
    return {"seq": seq, "ts_ns": ts, "count": count}, msgs


class PyBook:
    """Plain dict-based book with the same semantics as ob::BookV1/BookV2 (see the header of order_book.hpp)."""
    def __init__(self, base=DEFAULT_BASE, levels=DEFAULT_LEVELS):
        self.base, self.levels = base, levels
        self.orders = {}                       # id -> [price, qty, side]
        self.lv = ({}, {})                     # side -> price -> [qty, count]
        self.rejected = 0

    def apply(self, ev):
        t, side, qty, price, oid = ev
        if t == TYPE_ADD:
            if qty == 0 or not (0 <= price - self.base < self.levels) or oid in self.orders:
                self.rejected += 1
                return
            self.orders[oid] = [price, qty, side]
            l = self.lv[side].setdefault(price, [0, 0])
            l[0] += qty
            l[1] += 1
        elif t == TYPE_MODIFY:
            o = self.orders.get(oid)
            if o is None:
                self.rejected += 1
                return
            if qty == 0:
                return self.apply((TYPE_CANCEL, 0, 0, 0, oid))
            self.lv[o[2]][o[0]][0] += qty - o[1]
            o[1] = qty
        else:
            o = self.orders.pop(oid, None)
            if o is None:
                self.rejected += 1
                return
            l = self.lv[o[2]][o[0]]
            l[0] -= o[1]
            l[1] -= 1
            if l[1] == 0:
                del self.lv[o[2]][o[0]]

    def digest(self):
        h = 1469598103934665603
        def mix(x):
            nonlocal h
            h = ((h ^ (x & M64)) * 1099511628211) & M64
        for side in (SIDE_BUY, SIDE_SELL):
            for price in sorted(self.lv[side]):
                q, c = self.lv[side][price]
                mix(price & 0xFFFFFFFF); mix(q); mix(c)
            mix(M64)
        mix(len(self.orders))
        return h
