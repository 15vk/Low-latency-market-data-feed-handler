// bench_book.cpp - order book benchmarks.
//   A. ns/op and M ops/s: V1 (std::map + unordered_map) vs V2 (price ladder + bitmap + flat hash), steady state, median of reps with range
//   B. per-operation latency distribution (p50/p99/p99.9), timer floor subtracted: shows V1's allocation tail
//   C. feed -> book: zero-copy parse + book update straight from wire packets (ns per message)
//   D. sensitivity to the number of live orders (1k .. 500k): where the working set falls out of L1/L2/L3
// "Steady state" = the book is first filled to the target number of live orders (not timed), then 1M more operations are timed.
#include <algorithm>
#include <memory>
#include <chrono>
#include <string>
#include <vector>

#include "bench.hpp"
#include "envinfo.hpp"
#include "feed.hpp"
#include "json_out.hpp"
#include "order_book.hpp"
#include "workload.hpp"

using clk = std::chrono::steady_clock;
struct Range { double med, lo, hi; };
static Range summarize(std::vector<double> v) { std::sort(v.begin(), v.end()); return {v[v.size() / 2], v.front(), v.back()}; }
static void jr(JsonWriter& j, const char* key, const Range& r, const char* unit) { j.begin_object(key); j.kv((std::string("median_") + unit).c_str(), r.med); j.kv((std::string("min_") + unit).c_str(), r.lo); j.kv((std::string("max_") + unit).c_str(), r.hi); j.end_object(); }

struct Workload { std::vector<wl::Event> prefill, main; std::uint32_t live; };
static Workload make_workload(std::uint32_t live, std::size_t n_main, std::uint64_t seed = 1) {
    wl::Config c; c.seed = seed; c.target_live = live; auto all = wl::generate(std::size_t(live) * 4 + n_main, c);
    Workload w; w.live = live; w.prefill.assign(all.begin(), all.begin() + std::ptrdiff_t(live) * 4); w.main.assign(all.begin() + std::ptrdiff_t(live) * 4, all.end()); return w;
}
template <class Book> std::unique_ptr<Book> fresh(const Workload& w) {
    auto b = std::make_unique<Book>(ob::kDefaultBase, ob::kDefaultLevels, std::size_t(std::max<std::uint32_t>(w.live * 3, 1u << 12)));
    for (auto& e : w.prefill) wl::apply(*b, e);
    return b;
}
// ns per operation over the whole main stream
template <class Book> Range ns_per_op(const Workload& w, int reps) {
    std::vector<double> r; std::uint64_t acc = 0;
    for (int i = 0; i < reps; ++i) {
        auto b = fresh<Book>(w); auto t0 = clk::now();
        for (auto& e : w.main) acc += std::uint64_t(wl::apply(*b, e));
        auto t1 = clk::now(); bench::do_not_optimize(acc); bench::do_not_optimize(b->best_bid().price);
        r.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count() / double(w.main.size()));
    }
    return summarize(r);
}
template <class Book> bench::Histogram per_op_latency(const Workload& w, std::uint64_t floor_ticks) {
    auto b = fresh<Book>(w); bench::Histogram h; std::uint64_t acc = 0;
    for (auto& e : w.main) { std::uint64_t t0 = bench::tsc_begin(); acc += std::uint64_t(wl::apply(*b, e)); std::uint64_t t1 = bench::tsc_end(); std::uint64_t d = t1 - t0; h.record(bench::ticks_to_ns(d > floor_ticks ? d - floor_ticks : 0)); }
    bench::do_not_optimize(acc); return h;
}
// parse + book from packets
template <class Book> Range ns_per_msg_from_wire(const Workload& w, const wl::Capture& cap, int reps) {
    std::vector<double> r;
    for (int i = 0; i < reps; ++i) {
        auto b = fresh<Book>(w); ob::BookHandler<Book> h(*b); std::uint64_t msgs = 0; auto t0 = clk::now();
        for (std::size_t p = 0; p < cap.packets(); ++p) msgs += feed::parse(cap.packet(p), cap.len[p], h).msgs;
        auto t1 = clk::now(); bench::do_not_optimize(msgs); if (h.rejected()) { std::fprintf(stderr, "FATAL: rejected operations in a valid stream\n"); std::exit(1); }
        r.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count() / double(msgs));
    }
    return summarize(r);
}

int main(int argc, char** argv) {
    std::string out = "results/book.json"; std::size_t n_main = 1000000; int reps = 5;
    for (int i = 1; i < argc; ++i) { std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) out = argv[++i]; else if (a == "--ops" && i + 1 < argc) n_main = std::stoull(argv[++i]); else if (a == "--reps" && i + 1 < argc) reps = std::stoi(argv[++i]);
        else { std::fprintf(stderr, "usage: bench_book [--out f.json] [--ops N] [--reps R]\n"); return 2; } }
    envinfo::print(); JsonWriter j; envinfo::write(j); j.kv("ops_per_run", std::uint64_t(n_main)); j.kv("reps", reps);

    // timer floor (tsc_begin/tsc_end pair around nothing)
    std::uint64_t floor_ticks; { std::vector<std::uint64_t> v; for (int i = 0; i < 100000; ++i) { auto a = bench::tsc_begin(); auto b = bench::tsc_end(); v.push_back(b - a); } std::sort(v.begin(), v.end()); floor_ticks = v[v.size() / 2]; }
    std::printf("timer floor (tsc_begin/tsc_end pair): %llu ns (subtracted from per-op latencies)\n", (unsigned long long)bench::ticks_to_ns(floor_ticks)); j.kv("timer_floor_ns", bench::ticks_to_ns(floor_ticks));

    Workload w = make_workload(20000, n_main);
    std::printf("\n== A. steady state, 20k live orders, %zu ops, median of %d runs [min..max] ==\n", n_main, reps);
    Range v1 = ns_per_op<ob::BookV1>(w, reps), v2 = ns_per_op<ob::BookV2>(w, reps);
    std::printf("  BookV1 (map + unordered_map)         %7.1f ns/op  [%.1f .. %.1f]   %6.2f M ops/s\n", v1.med, v1.lo, v1.hi, 1e3 / v1.med);
    std::printf("  BookV2 (ladder + bitmap + flat hash) %7.1f ns/op  [%.1f .. %.1f]   %6.2f M ops/s\n", v2.med, v2.lo, v2.hi, 1e3 / v2.med);
    std::printf("  V2 is %.1fx faster than V1\n", v1.med / v2.med);
    j.begin_object("steady_state_20k_live"); jr(j, "v1_ns_per_op", v1, "ns"); jr(j, "v2_ns_per_op", v2, "ns"); j.kv("v2_mops", 1e3 / v2.med); j.kv("v1_mops", 1e3 / v1.med); j.kv("v2_vs_v1_x", v1.med / v2.med); j.end_object();

    std::printf("\n== B. per-operation latency, 20k live orders (timer floor subtracted) ==\n");
    auto h1 = per_op_latency<ob::BookV1>(w, floor_ticks), h2 = per_op_latency<ob::BookV2>(w, floor_ticks);
    h1.print("BookV1 per-op"); h2.print("BookV2 per-op");
    j.begin_object("per_op_latency"); envinfo::write_hist(j, "v1", h1); envinfo::write_hist(j, "v2", h2); j.end_object();

    std::printf("\n== C. wire packets -> zero-copy parse -> book (ns per message) ==\n");
    wl::Capture cap = wl::packetize(w.main);   // the main stream, packed 12 per packet; the book must already hold prefill, so build it first
    Range w1 = ns_per_msg_from_wire<ob::BookV1>(w, cap, reps), w2 = ns_per_msg_from_wire<ob::BookV2>(w, cap, reps);
    std::printf("  parse + BookV1   %7.1f ns/msg  [%.1f .. %.1f]\n  parse + BookV2   %7.1f ns/msg  [%.1f .. %.1f]   = %.1f M msgs/s per core\n", w1.med, w1.lo, w1.hi, w2.med, w2.lo, w2.hi, 1e3 / w2.med);
    j.begin_object("wire_to_book"); jr(j, "v1_ns_per_msg", w1, "ns"); jr(j, "v2_ns_per_msg", w2, "ns"); j.kv("v2_mmsgs_per_s_per_core", 1e3 / w2.med); j.kv("messages_per_packet", double(cap.messages) / double(cap.packets())); j.end_object();

    std::printf("\n== D. sensitivity to the number of live orders (V2 hash table = 16 B x 2^k slots) ==\n  %-10s %-14s %-12s %-12s\n", "live", "V2 table", "V1 ns/op", "V2 ns/op");
    j.begin_object("live_order_sweep");
    for (std::uint32_t live : {1000u, 20000u, 100000u, 500000u}) {
        Workload ws = make_workload(live, 1000000); Range a = ns_per_op<ob::BookV1>(ws, 3), b = ns_per_op<ob::BookV2>(ws, 3);
        std::size_t slots = 16; while (slots < 2 * std::size_t(std::max<std::uint32_t>(live * 3, 1u << 12))) slots <<= 1;
        std::printf("  %-10u %-14s %-12.1f %-12.1f\n", live, (std::to_string(slots * 16 / 1024) + " KB").c_str(), a.med, b.med);
        j.begin_object(("live_" + std::to_string(live)).c_str()); j.kv("v1_ns_per_op", a.med); j.kv("v2_ns_per_op", b.med); j.kv("v2_table_kb", std::uint64_t(slots * 16 / 1024)); j.end_object();
    }
    j.end_object();
    if (!j.write_file(out)) { std::fprintf(stderr, "cannot write %s\n", out.c_str()); return 1; }
    std::printf("\nwrote %s\n", out.c_str()); return 0;
}
