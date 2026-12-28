# Results summary

Measured on: **AMD Ryzen 7 7735HS with Radeon Graphics**, 16 online CPUs, inside a virtual machine, kernel 6.6.87.2-microsoft-standard-WSL2, `13.3.0`
Build flags: `-std=c++20 -O2 -DNDEBUG -march=native`; TSC 3.194 GHz.

> These numbers were measured inside a VM. Tail latencies (p99.9 and above) in a VM include hypervisor scheduling noise; re-run `make results` on bare-metal Linux before quoting tails as hardware behaviour.

## Correctness
- unit/randomized tests: PASSED
- ThreadSanitizer on ring tests and the full pipeline: CLEAN
- ThreadSanitizer on the deliberately broken (relaxed-ordering) ring: reports the race (the check works)

## Order book (20k live orders, steady state)
| | ns/op median [min..max] | M ops/s | per-op p50 / p99 / p99.9 (ns) |
|---|---|---|---|
| V1 `std::map` + `unordered_map` | 67.7 [67.1..69.1] | 14.78 | 71 / 143 / 271 |
| V2 ladder + bitmap + flat hash | 11.7 [11.4..11.8] | 85.78 | 20 / 50 / 143 |

V2 is **5.8x** faster than V1. Wire packet -> zero-copy parse -> V2 book: **13.7 ns/message = 73.1 M msgs/s on one core** (V1: 73.5 ns/message).

Live-order sweep (ns/op, V1 -> V2): 1000 live: 47.3 -> 8.9, 20000 live: 67.8 -> 11.8, 100000 live: 75.1 -> 19.2, 500000 live: 239.2 -> 35.0

## SPSC ring vs mutex queues (producer cpu 0 -> consumer cpu 2)
| | throughput M items/s median [min..max] | one-way hand-off p50 / p99 / p99.9 (ns) |
|---|---|---|
| lock-free SPSC | 105.6 [69.2..109.0] | 71 / 183 / 12543 |
| mutex (polling) | 6.5 [6.2..6.6] | 407 / 1535 / 8959 |
| mutex + condvar | 7.4 [7.3..7.8] | 13823 / 25599 / 63487 |

Lock-free vs mutex: **16.3x** throughput, **5.7x** lower p50 hand-off. Ablation (u64 items, M/s): naive 71, +padding 71 (1.0x), +cached indices 66 (0.9x), both 86 (1.2x).

## Whole pipeline, unpaced (receiver thread -> SPSC -> strategy thread, V2 book)
**50.31 M msgs/s** median [48.07..51.72] over 5 runs; 4.19 M packets/s; strategy thread busy 16.7 ns/message (includes two timestamp reads). Final book matched the reference in 5/5 runs.

### Queue / book ablation (unpaced, M msgs/s)
| configuration | median [min..max] |
|---|---|
| lock-free SPSC ring + V2 | 51.76 [51.11..52.65] |
| mutex ring (polling) + V2 | 20.28 [17.51..22.99] |
| mutex + condvar + V2 | 16.34 [14.94..18.76] |
| lock-free SPSC ring + V1 | 12.37 [11.96..12.56] |
| mutex ring (polling) + V1 | 9.78 [9.73..9.85] |
| mutex + condvar + V1 | 8.94 [8.88..9.36] |

## End-to-end latency (paced replay, 100000 packets/s, ~12.0 messages/packet)
| metric | p50 | p99 | p99.9 | max |
|---|---|---|---|---|
| rx -> book updated (end-to-end) | 0.72 us | 2.11 us | 20.48 us | 166.4 us |
| wait in ring | 0.07 us | 0.83 us | 18.94 us | 165.1 us |
| parse + book + signal | 0.61 us | 1.25 us | 2.05 us | 36.5 us |
| e2e from intended send time | 0.77 us | 7.04 us | 56.32 us | 171.7 us |

245000 latency samples; lost packets 0; final book matches reference: True; timestamp read pair costs about 20-45 ns and is included in `proc`.

## Coordinated omission demo (3000-us stall every 10000 packets, ring 64, 100000 pps)
Naive (from receive time): p99 33.8 us, p99.9 2949.1 us. Corrected (from intended send time): p99 2064.4 us, p99.9 2949.1 us. **The naive p99 understates the corrected one by 61x.**

## Optimisation ladder (paced replay, e2e latency, median of 3 runs per step)
| step (cumulative) | p50 us | p99 us [min..max] | p99.9 us |
|---|---|---|---|
| 0. textbook: condvar queue + V1 book, threads unpinned | 8.70 | 33.79 [24.57..35.84] | 104.4 |
| 1. + pin threads to separate cores | 1.50 | 4.99 [4.86..5.12] | 29.2 |
| 2. + lock-free SPSC ring (was mutex) | 1.31 | 7.42 [4.61..1114.11] | 67.6 |
| 3. + allocation-free V2 book (was V1) | 0.73 | 2.81 [2.11..2.94] | 34.8 |

p99 goes from 33.79 us to 2.81 us (**92% lower**), p50 from 8.70 to 0.73 us.

## Live UDP run (Python replay -> loopback -> C++ receiver)
83334 packets received, lost by sequence gap 0, ring-full drops 0, final book matches reference: True. rx -> book p50 0.62 us / p99 3.01 us / p99.9 4980.73 us.
Wire age (sender's intended timestamp -> receipt; includes Python sender timing and the kernel): p50 4.4 us, p99 16.1 us.

