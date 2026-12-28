// bench_ring.cpp - the queue benchmarks.
//   1. throughput:        producer -> consumer as fast as possible (items/s), median of reps, with range
//   2. hand-off latency:  one item at a time into an EMPTY queue, one-way latency (producer stamp -> consumer sees it), p50/p99/p99.9
//   3. ablation:          naive ring -> + cache-line padding -> + cached indices   (what each trick is worth)
// Both threads are pinned to different physical cores (affinity.hpp). Output: console table + JSON.
#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>

#include "affinity.hpp"
#include "bench.hpp"
#include "envinfo.hpp"
#include "json_out.hpp"
#include "spsc_ring.hpp"

using clk = std::chrono::steady_clock;
struct alignas(64) Item { std::uint64_t v; };                    // one cache line per item (like a packet slot header)

// ---------------------------------------------------------------------------------------------- ablation rings (u64 items)
template <bool Pad, bool Cache> class AblRing {
    static constexpr std::size_t N = 1024, MASK = N - 1;
    struct Padded { alignas(64) std::atomic<std::uint64_t> head{0}; alignas(64) std::atomic<std::uint64_t> tail{0}; alignas(64) std::uint64_t head_cache = 0; alignas(64) std::uint64_t tail_cache = 0; };
    struct Packed { std::atomic<std::uint64_t> head{0}; std::atomic<std::uint64_t> tail{0}; std::uint64_t head_cache = 0; std::uint64_t tail_cache = 0; };   // all four on ONE line
    using Idx = std::conditional_t<Pad, Padded, Packed>;
    alignas(64) std::uint64_t buf_[N]; alignas(64) Idx ix_;
public:
    bool push(std::uint64_t x) {
        std::uint64_t t = ix_.tail.load(std::memory_order_relaxed);
        if constexpr (Cache) { if (t - ix_.head_cache == N) { ix_.head_cache = ix_.head.load(std::memory_order_acquire); if (t - ix_.head_cache == N) return false; } }
        else { if (t - ix_.head.load(std::memory_order_acquire) == N) return false; }
        buf_[t & MASK] = x; ix_.tail.store(t + 1, std::memory_order_release); return true;
    }
    bool pop(std::uint64_t& x) {
        std::uint64_t h = ix_.head.load(std::memory_order_relaxed);
        if constexpr (Cache) { if (h == ix_.tail_cache) { ix_.tail_cache = ix_.tail.load(std::memory_order_acquire); if (h == ix_.tail_cache) return false; } }
        else { if (h == ix_.tail.load(std::memory_order_acquire)) return false; }
        x = buf_[h & MASK]; ix_.head.store(h + 1, std::memory_order_release); return true;
    }
};

// ---------------------------------------------------------------------------------------------- generic runners
// Throughput: returns million items per second.
template <class Push, class Pop> double run_throughput(Push push, Pop pop, std::uint64_t n, int cpu_p, int cpu_c) {
    std::atomic<int> ready{0}; std::atomic<bool> go{false}; clk::time_point t0, t1; std::uint64_t sum = 0;
    std::thread cons([&] { affinity::pin_this_thread(cpu_c); ready.fetch_add(1); while (!go.load(std::memory_order_acquire)) {}
        std::uint64_t got = 0, s = 0; while (got < n) { std::uint64_t x; if (pop(x)) { s += x; ++got; } } t1 = clk::now(); sum = s; });
    std::thread prod([&] { affinity::pin_this_thread(cpu_p); ready.fetch_add(1); while (!go.load(std::memory_order_acquire)) {}
        for (std::uint64_t i = 1; i <= n; ++i) while (!push(i)) {} });
    while (ready.load() < 2) {}
    t0 = clk::now(); go.store(true, std::memory_order_release); prod.join(); cons.join();
    bench::do_not_optimize(sum);
    if (sum != n * (n + 1) / 2) { std::fprintf(stderr, "FATAL: checksum mismatch (queue lost or duplicated items)\n"); std::exit(1); }
    return double(n) / std::chrono::duration<double>(t1 - t0).count() / 1e6;
}

struct Range { double med, lo, hi; };
static Range summarize(std::vector<double> v) { std::sort(v.begin(), v.end()); return {v[v.size() / 2], v.front(), v.back()}; }

template <class Queue> Range tp_queue(std::uint64_t n, int reps, int cp, int cc) {          // Queue has push(Item)/pop(Item&)
    std::vector<double> r; for (int i = 0; i < reps; ++i) { Queue q(1024);
        r.push_back(run_throughput([&](std::uint64_t x) { Item it{x}; return q.push(it); }, [&](std::uint64_t& x) { Item it; if (!q.pop(it)) return false; x = it.v; return true; }, n, cp, cc)); }
    return summarize(r);
}
template <class Ring> Range tp_abl(std::uint64_t n, int reps, int cp, int cc) {
    std::vector<double> r; for (int i = 0; i < reps; ++i) { auto* q = new Ring(); r.push_back(run_throughput([&](std::uint64_t x) { return q->push(x); }, [&](std::uint64_t& x) { return q->pop(x); }, n, cp, cc)); delete q; }
    return summarize(r);
}

// Hand-off latency: the producer waits `gap_ns` between items so the consumer is always idle-waiting (queue empty), stamps the TSC into the item,
// pushes; the consumer reads the TSC when it sees the item. Same machine => same TSC. One-way latency.
template <class Queue> bench::Histogram handoff(std::size_t samples, std::uint64_t gap_ns, int cp, int cc) {
    Queue q(1024); bench::Histogram h; std::atomic<int> ready{0};
    const std::uint64_t warm = 2000, total = samples + warm; const std::uint64_t gap_ticks = std::uint64_t(double(gap_ns) * bench::ticks_per_ns());
    std::thread cons([&] { affinity::pin_this_thread(cc); ready.fetch_add(1);
        for (std::uint64_t got = 0; got < total;) { Item* it = q.peek(); if (!it) continue;
            unsigned aux; std::uint64_t now = __rdtscp(&aux); std::uint64_t sent = it->v; q.release();
            if (got++ >= warm) h.record(bench::ticks_to_ns(now > sent ? now - sent : 0)); } });
    std::thread prod([&] { affinity::pin_this_thread(cp); ready.fetch_add(1); while (ready.load() < 2) {}
        for (std::uint64_t i = 0; i < total; ++i) {
            unsigned aux; std::uint64_t until = __rdtscp(&aux) + gap_ticks; while (__rdtscp(&aux) < until) _mm_pause();   // idle gap
            Item* s; while (!(s = q.claim())) {}
            s->v = __rdtscp(&aux); q.commit(); } });
    prod.join(); cons.join(); return h;
}

static void write_range(JsonWriter& j, const char* key, const Range& r) { j.begin_object(key); j.kv("median_mops", r.med); j.kv("min_mops", r.lo); j.kv("max_mops", r.hi); j.end_object(); }

int main(int argc, char** argv) {
    std::string out = "results/ring.json"; std::uint64_t items = 20000000, samples = 200000, gap_ns = 20000; int reps = 5; auto pr = affinity::default_core_pair(); int cp = pr.first, cc = pr.second;
    for (int i = 1; i < argc; ++i) { std::string a = argv[i]; auto nx = [&] { return i + 1 < argc ? argv[++i] : (std::fprintf(stderr, "missing value for %s\n", a.c_str()), std::exit(2), nullptr); };
        if (a == "--out") out = nx(); else if (a == "--items") items = std::stoull(nx()); else if (a == "--samples") samples = std::stoull(nx()); else if (a == "--gap-ns") gap_ns = std::stoull(nx());
        else if (a == "--reps") reps = std::stoi(nx()); else if (a == "--cpu-p") cp = std::stoi(nx()); else if (a == "--cpu-c") cc = std::stoi(nx());
        else { std::fprintf(stderr, "usage: bench_ring [--out f.json] [--items N] [--samples N] [--gap-ns N] [--reps R] [--cpu-p C] [--cpu-c C]\n"); return 2; } }
    envinfo::print(); std::printf("producer cpu %d, consumer cpu %d (hyper-thread siblings of cpu %d: %zu)\n", cp, cc, cp, affinity::siblings_of(cp).size());
    JsonWriter j; envinfo::write(j); j.kv("producer_cpu", cp); j.kv("consumer_cpu", cc); j.kv("items_per_throughput_run", items); j.kv("throughput_reps", reps);

    // timer floor: back-to-back rdtscp pair, so you can judge the latency numbers
    { bench::Histogram f; for (int i = 0; i < 200000; ++i) { unsigned a; std::uint64_t t0 = __rdtscp(&a), t1 = __rdtscp(&a); f.record(bench::ticks_to_ns(t1 - t0)); }
      std::printf("timer floor (rdtscp pair): p50 %llu ns\n", (unsigned long long)f.percentile(50)); j.kv("timer_floor_p50_ns", f.percentile(50)); }

    std::printf("\n== throughput (million items/s, median of %d runs, [min..max]); %llu items per run, 64-byte items ==\n", reps, (unsigned long long)items);
    Range t_spsc = tp_queue<q::SpscRing<Item>>(items, reps, cp, cc), t_mtx = tp_queue<q::MutexRing<Item>>(items / 10, reps, cp, cc), t_cv = tp_queue<q::CvRing<Item>>(items / 40, reps, cp, cc);
    auto show = [](const char* n, const Range& r) { std::printf("  %-34s %8.2f  [%.2f .. %.2f]\n", n, r.med, r.lo, r.hi); };
    show("SpscRing (lock-free)", t_spsc); show("MutexRing (mutex, polling)", t_mtx); show("CvRing (mutex + condvar)", t_cv);
    std::printf("  lock-free vs mutex: %.1fx   lock-free vs condvar: %.1fx\n", t_spsc.med / t_mtx.med, t_spsc.med / t_cv.med);
    j.begin_object("throughput"); write_range(j, "spsc", t_spsc); write_range(j, "mutex", t_mtx); write_range(j, "condvar", t_cv); j.kv("spsc_vs_mutex_x", t_spsc.med / t_mtx.med); j.kv("spsc_vs_condvar_x", t_spsc.med / t_cv.med); j.end_object();

    std::printf("\n== ablation: what each trick is worth (u64 items, million items/s, median of %d) ==\n", reps);
    Range a_naive = tp_abl<AblRing<false, false>>(items, reps, cp, cc), a_pad = tp_abl<AblRing<true, false>>(items, reps, cp, cc), a_cache = tp_abl<AblRing<false, true>>(items, reps, cp, cc), a_both = tp_abl<AblRing<true, true>>(items, reps, cp, cc);
    show("naive (all on one line, no cache)", a_naive); show("+ cache-line padding only", a_pad); show("+ cached indices only", a_cache); show("+ padding + cached indices", a_both);
    std::printf("  padding alone: %.1fx   caching alone: %.1fx   both: %.1fx   (vs naive)\n", a_pad.med / a_naive.med, a_cache.med / a_naive.med, a_both.med / a_naive.med);
    j.begin_object("ablation"); write_range(j, "naive", a_naive); write_range(j, "padding_only", a_pad); write_range(j, "cached_only", a_cache); write_range(j, "padding_and_cached", a_both);
    j.kv("padding_x", a_pad.med / a_naive.med); j.kv("cached_x", a_cache.med / a_naive.med); j.kv("both_x", a_both.med / a_naive.med); j.end_object();

    std::printf("\n== one-way hand-off latency into an idle queue (%llu samples, %llu us gap between items) ==\n", (unsigned long long)samples, (unsigned long long)(gap_ns / 1000));
    auto hs = handoff<q::SpscRing<Item>>(samples, gap_ns, cp, cc); auto hm = handoff<q::MutexRing<Item>>(samples, gap_ns, cp, cc); auto hc = handoff<q::CvRing<Item>>(std::min<std::uint64_t>(samples, 50000), gap_ns, cp, cc);
    hs.print("SpscRing hand-off"); hm.print("MutexRing hand-off"); hc.print("CvRing hand-off (sleeping consumer)");
    j.begin_object("handoff_latency"); j.kv("gap_ns", gap_ns); envinfo::write_hist(j, "spsc", hs); envinfo::write_hist(j, "mutex", hm); envinfo::write_hist(j, "condvar", hc);
    j.kv("spsc_vs_mutex_p50_x", double(hm.percentile(50)) / double(std::max<std::uint64_t>(1, hs.percentile(50)))); j.kv("spsc_vs_mutex_p99_9_x", double(hm.percentile(99.9)) / double(std::max<std::uint64_t>(1, hs.percentile(99.9))));
    j.end_object();
    if (!j.write_file(out)) { std::fprintf(stderr, "cannot write %s\n", out.c_str()); return 1; }
    std::printf("\nwrote %s\n", out.c_str()); return 0;
}
