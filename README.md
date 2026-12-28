# Low-latency market-data pipeline (C++20)

A small but complete market-data path, built the way a low-latency trading system is built, with a test and a measured number for every claim.

```
 Python (tools/replay.py)                 C++ (build/pipeline)
 ------------------------      UDP        ---------------------------------------------------------------
 capture file  ->  paced   ------------->  receiver thread        SPSC ring          strategy thread
 (MDF1)           sender      loopback     (pinned to core A)     (lock-free,        (pinned to core B)
                                           recvfrom() INTO a   -> cache-line padded, -> peek() slot in place
                                           ring slot, stamp rx     acquire/release)    parse (zero-copy views)
                                                                                       order book update (no malloc)
                                                                                       top-of-book "signal"
                                                                                       stamp done, record latency
```

| Piece | File | What it is |
|---|---|---|
| Wire format + parser | `include/feed.hpp` | 16-byte header + length-prefixed messages (ADD / MODIFY / CANCEL), little-endian, forward compatible. Zero-copy parser that never reads past the buffer. |
| Order book | `include/order_book.hpp` | **V1**: `std::map` + `unordered_map` (reference). **V2**: flat price ladder + 2-level bitmap for best bid/ask + open-addressing order table; nothing is allocated after construction. |
| SPSC queue | `include/spsc_ring.hpp` | Lock-free ring (acquire/release, padded indices, cached indices), plus mutex and condvar baselines with the same interface. |
| Pipeline | `src/pipeline.cpp` | Receiver thread -> ring -> strategy thread. Replay or UDP input, core pinning, latency histograms, drop/gap detection, JSON + CSV output. |
| Timing | `include/bench.hpp` | TSC timestamps, calibration, log-linear histogram (<= 3.1% error), compiler barriers. |
| Python tools | `tools/` | `gen_feed.py`, `replay.py` (UDP replay), `alert.py` (latency/drop alert), `plot.py`, `collect.py`, `mdlib.py` (independent Python wire format and order book). |

## Quick start

Needs Linux (WSL2 is fine), `g++` >= 11, `make`, `python3` with `matplotlib` (plots only). x86-64 only (it uses the TSC).

```bash
make              # build everything into build/
make test         # all tests (ASan + UBSan, optimized, Python)
make tsan         # ThreadSanitizer
make results      # THE ONE COMMAND: everything above + all benchmarks + plots, about 4-5 minutes
make results QUICK=1   # about 1.5 minutes, smaller sizes
```

Everything lands in **`results/`**. Start with:

* `results/SUMMARY.md`: all numbers with ranges and the environment they were measured on
* `results/cv_numbers.md`: each CV placeholder (`[X]`, `[A]/[B]/[C]`, ...) mapped to its measured value and source file
* `results/*.png`: plots (latency percentiles, coordinated-omission demo, ring, order book, ablations)
* `results/*.json`, `*.csv`: raw data (every benchmark writes one; the plots and summary are generated *from* these)

Other targets: `make udp` (live Python -> UDP -> C++ demo), `make bench`, `make flame` (perf flame graph, see below), `make clean`.
Manual runs: `build/pipeline --help`.

```bash
# latency run: 100k packets/s, ~1.2M messages/s
build/pipeline --events 3000000 --rate 100000 --out results/my_run.json
# throughput run (as fast as possible) with the textbook queue and the simple book, to see the difference
build/pipeline --events 6000000 --rate 0 --queue cv --book v1
# live UDP: terminal 1, then terminal 2
build/pipeline --mode udp --port 9000 --capture data/udp_capture.mdf --out results/live.json
python3 tools/gen_feed.py --events 500000 --out data/udp_capture.mdf && python3 tools/replay.py data/udp_capture.mdf --rate 50000
python3 tools/alert.py results/live.json --samples results/live.samples.csv --p99-us 500 --max-drops 0
```

## The wire format (little-endian)

Header (16 B): `magic u16 = 0x4D44 | version u8 = 1 | count u8 | seq u32 | ts_ns u64`. Then `count` messages, each starting `type u8 | len u8` where `len` is the whole message length.

| type | len | fields (offset) |
|---|---|---|
| ADD = 1 | 24 | side u8 (2), price i32 ticks (4), order_id u64 (8), qty u32 (16) |
| MODIFY = 2 | 16 | new_qty u32 (4), order_id u64 (8) |
| CANCEL = 3 | 16 | order_id u64 (8) |

Max datagram 1472 B (1500 MTU - IP - UDP). Unknown types are skipped using `len`, so a newer sender does not break an older receiver. `seq` increases by one per packet: a jump means lost datagrams.

## What is measured, and how

All latencies are taken in the strategy thread from the TSC (`rdtscp`), read by two different cores (invariant TSC, so comparable).

| name | meaning |
|---|---|
| `e2e` | packet stamped in the receiver -> book updated (and top of book read) |
| `queue` | wait inside the ring |
| `proc` | parse + book update + signal |
| `e2e_intended` | replay mode: measured from the time the packet **should** have been sent (see coordinated omission) |
| `wire_age` | UDP mode: sender's intended timestamp -> receipt |

Methodology: warm-up packets dropped, medians of N runs with `[min..max]` reported, the timer cost is measured and reported (a back-to-back timestamp pair costs about 20 ns here; it is included in `proc`), percentiles come from a fixed-size log-linear histogram (never an average, error <= 3.1%), and the environment (CPU, VM or not, kernel, compiler, flags) is written into every JSON file.

**Coordinated omission.** A load generator that waits for a slow system and then sends the next request hides the delay. Here the replay sender follows a fixed schedule; if the receiver blocks on a full ring the packet is late, and `e2e_intended` charges that lateness to the latency. `make results` includes a demo: a 3 ms stall is injected every 10,000 packets into a 64-slot ring; the naive p99 is far below the corrected p99 (numbers in `SUMMARY.md`, plot `coordinated_omission.png`).

**Unpaced runs** (`--rate 0`) measure throughput. Their latency numbers are meaningless (the ring is always full, latency = queue depth x service time) and should not be quoted.

## Why it is fast (and the evidence)

* **Allocation-free hot path.** V2 allocates only in its constructor. A test hooks `operator new` and asserts 0 allocations over 400,000 operations (V1 makes ~160,000).
* **Flat data.** Price levels are an array indexed by `price - base`; best bid/ask is a bitmap + `clz`/`ctz`, O(1); the order table is one array with linear probing and backward-shift deletion (no tombstones). `bench_book` has a live-order sweep showing where the working set leaves the cache.
* **Lock-free SPSC ring.** Each index is written by exactly one thread. Acquire/release gives exactly the ordering needed: the producer's release store of `tail` makes the slot contents visible to the consumer's acquire load. Head, tail and each side's private cache sit on separate 64-byte lines (no false sharing), and each side re-reads the other's index only when its cached copy says full/empty. `bench_ring` has an ablation: naive -> padding -> cached indices -> both.
* **Zero-copy.** In UDP mode `recvfrom` writes straight into the ring slot; the parser hands out views (pointer + offset), the strategy reads fields with `memcpy` loads that compile to single `mov`s.
* **Pinned threads** on two different physical cores (hyper-thread siblings are avoided automatically).

## Correctness: how you know the numbers mean something

| Check | What it proves |
|---|---|
| `tests/test_feed.cpp` (10 tests, 600k-input fuzz, ASan+UBSan) | parser never reads out of bounds, every truncation rejected, unknown types skipped |
| `tests/test_order_book.cpp` | **differential test**: V2 must agree with V1 on every result code and the full book state over 1.8M random operations including ~6% invalid ones; tiny-table hash stress (wrap-around, backward shift); bitmap word boundaries; zero allocations |
| mutation testing | I broke the order book on purpose in 4 ways (wrong shift condition, forgot to clear a bitmap bit, wrong modify delta, wrong bit set); every mutant is caught by the tests |
| `tests/test_spsc.cpp` | FIFO, wrap-around, claim/commit in place, two real threads moving millions of 64-byte messages (no loss, no reorder, no torn payload), run under ThreadSanitizer |
| `make tsan` | TSan on the ring and on the **whole pipeline** with all three queues: no race |
| `make tsan-negative` | the same ring built with relaxed memory orders **is** flagged by TSan: proof that the clean runs are not just TSan being silent |
| final-book digest | every pipeline run compares the final book with a reference built sequentially from the same packets (exit code 3 if it differs although nothing was lost) |
| `tests/test_tools.py` | Python generator is **byte-identical** to the C++ generator; an independent Python order book and C++ V1 and V2 produce the same digest; live UDP run with deliberately dropped packets reports exactly those gaps; alert rules, including a burst a whole-run p99 would hide |

## Limits (read before quoting numbers)

* **The environment matters more than the code.** In a VM (cloud, WSL2, Hyper-V) the p99.9+ tail contains hypervisor scheduling noise, and with only 2 CPUs the two spinning threads leave no room for anything else. `SUMMARY.md` states whether the run was in a VM. Quote tails only from bare-metal runs, and say which machine.
* This is a loopback UDP path through the Linux kernel, not kernel bypass (no DPDK / AF_XDP / Solarflare): the kernel UDP stack costs microseconds. The sections of the pipeline *after* the socket are what the nanosecond numbers describe.
* The Python sender is precise to roughly tens to hundreds of microseconds, so UDP-mode `wire_age` mostly measures the sender. Use replay mode (same-process, TSC-timed) for latency numbers and UDP mode for the functional end-to-end demo, gap detection and alerting.
* On a 2-CPU machine the UDP demo competes with the Python sender for CPUs and shows large latencies; run it on a machine with >= 4 CPUs.
* The book mirrors an exchange feed: no matching, no crossing check. Price window is 4096 ticks around a base (`kMaxLevels`); out-of-window prices are rejected and counted. The order table has fixed capacity (`--max-orders`, default 131,072 live orders) and returns `Full` rather than growing.
* A loss at the very end of a stream cannot be seen by sequence gaps (no later packet reveals it).
* x86-64 only (TSC timestamps). `-march=native` makes binaries machine specific; override with `ARCH=`.
* **Flame graphs:** `make flame` needs `perf`. It was not available where I developed this, so no flame graph is included; the optimisation numbers in the ladder come from measured A/B configurations, not from perf. Do not claim "perf flame graphs drove N optimisations" on a CV until you have run `make flame`, looked at it, and can explain what it showed.

## perf flame graph (do this on your machine)

```bash
sudo apt install linux-tools-generic linux-tools-$(uname -r)    # on WSL2 you may need to build perf from the WSL2 kernel source
sudo sysctl kernel.perf_event_paranoid=1
make flame        # -> results/flamegraph.svg, results/perf_top_symbols.txt
```
Look for: how much of the strategy thread is `feed::parse`, `BookV2::add/cancel/modify`, hash probing, and the timestamp reads. Try one change, re-run `make results`, and keep the before/after numbers: that is the optimisation story.

## WSL2 notes

* ThreadSanitizer fails with "unexpected memory mapping" on some kernels; the Makefile runs it under `setarch -R` automatically.
* `nproc` shows what you gave WSL (`%UserProfile%\.wslconfig`: `processors=8`). More CPUs = less noise.
* For the quietest runs close other apps, plug the laptop in, and use the High performance power plan on Windows.

## Layout

```
include/   feed.hpp order_book.hpp spsc_ring.hpp workload.hpp bench.hpp affinity.hpp envinfo.hpp json_out.hpp
src/       pipeline.cpp (the application)   mdtool.cpp (generator and digest helper)
bench/     bench_book.cpp  bench_ring.cpp   (the parser benchmark is tests/test_feed.cpp built with -DBENCH)
tests/     test_feed.cpp test_order_book.cpp test_spsc.cpp test_tools.py check.hpp
tools/     gen_feed.py replay.py alert.py plot.py collect.py mdlib.py
scripts/   udp_demo.sh flamegraph.sh env.sh
results/   written by `make results`
```

## Interview crib: be able to answer these from this project

1. *Why acquire/release and not seq_cst or relaxed?* The release store of `tail` orders the slot write before the index update; the acquire load pairs with it. Relaxed would let the consumer see the index before the data (TSan flags exactly that in `tsan-negative`); seq_cst adds a full fence on x86 stores for no benefit in SPSC.
2. *What is false sharing and how did you measure it?* Two variables on one cache line written by different cores bounce the line between them. `bench_ring` ablation: indices on one line vs padded vs padded + cached.
3. *Why a bitmap for the best price?* Best bid/ask is "highest/lowest set bit": two `clz` instructions instead of walking a tree.
4. *Why open addressing with backward shift?* One flat array = one cache line per lookup typically; no tombstones, so probe lengths do not degrade with churn.
5. *What is coordinated omission?* See above; the demo shows a naive p99 that is a fraction of the corrected one.
6. *Why median of N with ranges, and why a timer floor?* Single runs lie; a timestamp pair costs about 20 ns, which is the same order as the thing being measured.
7. *What would you do next?* Kernel bypass (AF_XDP/DPDK), huge pages for the order table (TLB misses show up in the live-order sweep), multi-instrument sharding, NUMA-aware placement, `isolcpus` + `SCHED_FIFO` for a quiet core.
