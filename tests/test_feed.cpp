// Tests + benchmark for feed.hpp.
// Test : g++ -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined feed_test.cpp -o feed_test
// Bench: g++ -std=c++20 -O2 -DBENCH -Wall -Wextra feed_test.cpp -o feed_bench        (bench.hpp must be in the same folder)
#pragma GCC diagnostic ignored "-Wstringop-overflow"   // GCC false positive: it cannot see through our counting operator new
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <random>
#include <vector>
#include "feed.hpp"
#ifdef BENCH
#include "bench.hpp"
#endif

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::printf("FAIL line %d: %s\n", __LINE__, #__VA_ARGS__); ++g_fail; } } while (0)
static int g_fail = 0;

// count every heap allocation, to PROVE the parser makes none
static std::atomic<long> g_news{0};
void* operator new(std::size_t n) { g_news.fetch_add(1, std::memory_order_relaxed); if (void* p = std::malloc(n)) return p; throw std::bad_alloc(); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

using namespace feed;
struct Ev { int kind; std::uint64_t id; std::int32_t price; std::uint32_t qty; int side; bool operator==(const Ev&) const = default; };
struct Recorder {                                   // copies everything out (fine in tests)
    std::vector<Ev> ev;
    void on_add(AddView v)       { ev.push_back({1, v.order_id(), v.price(), v.qty(), int(v.side())}); }
    void on_modify(ModifyView v) { ev.push_back({2, v.order_id(), 0, v.new_qty(), 0}); }
    void on_cancel(CancelView v) { ev.push_back({3, v.order_id(), 0, 0, 0}); }
};
struct Counter { long n = 0; std::uint64_t sum = 0;  // allocation-free handler
    void on_add(AddView v)       { ++n; sum += v.order_id() + std::uint64_t(v.price()) + v.qty(); }
    void on_modify(ModifyView v) { ++n; sum += v.order_id() + v.new_qty(); }
    void on_cancel(CancelView v) { ++n; sum += v.order_id(); } };

alignas(64) static std::uint8_t g_buf[2048];
static std::size_t make_sample(std::vector<Ev>& want, std::uint32_t seq = 7, std::uint64_t ts = 123456789) {
    PacketBuilder b(g_buf, sizeof g_buf, seq, ts); want.clear();
    CHECK(b.add(Side::Buy, 10050, 100, 1));    want.push_back({1, 1, 10050, 100, 0});
    CHECK(b.add(Side::Sell, -5, 7, 2));        want.push_back({1, 2, -5, 7, 1});          // negative price is legal (signed ticks)
    CHECK(b.modify(1, 60));                    want.push_back({2, 1, 0, 60, 0});
    CHECK(b.cancel(0xFFFFFFFFFFFFFFFFull));    want.push_back({3, 0xFFFFFFFFFFFFFFFFull, 0, 0, 0});
    return b.finish();
}

static void test_layout() {
    static_assert(kAddSize % 8 == 0 && kModifySize % 8 == 0 && kCancelSize % 8 == 0 && kHeaderSize % 8 == 0);
    std::vector<Ev> want; std::size_t n = make_sample(want);
    CHECK(n == kHeaderSize + kAddSize * 2 + kModifySize + kCancelSize);
    CHECK(g_buf[0] == 0x44 && g_buf[1] == 0x4D);                                           // magic 0x4D44, little-endian on the wire
    CHECK(g_buf[3] == 4);                                                                  // count
}
static void test_round_trip() {
    std::vector<Ev> want; std::size_t n = make_sample(want, 99, 555); Recorder r;
    ParseResult res = parse(g_buf, n, r);
    CHECK(res.status == Status::Ok && res.msgs == 4 && res.unknown == 0 && res.seq == 99 && res.ts_ns == 555 && res.consumed == n);
    CHECK(r.ev == want);
}
static void test_header_errors() {
    std::vector<Ev> want; std::size_t n = make_sample(want); Recorder r;
    CHECK(parse(g_buf, 0, r).status == Status::TooShort && parse(g_buf, kHeaderSize - 1, r).status == Status::TooShort);
    g_buf[0] ^= 1; CHECK(parse(g_buf, n, r).status == Status::BadMagic); g_buf[0] ^= 1;
    g_buf[2] = 2;  CHECK(parse(g_buf, n, r).status == Status::BadVersion); g_buf[2] = kVersion;
    CHECK(r.ev.empty());                                                                   // nothing delivered on a bad header
    CHECK(parse(g_buf, n, r).status == Status::Ok);
}
static void test_truncation_at_every_length() {                                           // ASan proves no read past the end
    std::vector<Ev> want; std::size_t n = make_sample(want);
    for (std::size_t cut = 0; cut < n; ++cut) {
        std::vector<std::uint8_t> exact(g_buf, g_buf + cut);                              // heap copy of EXACTLY cut bytes: any overread is caught
        Recorder r; ParseResult res = parse(exact.data(), exact.size(), r);
        CHECK(res.status != Status::Ok);
        CHECK(res.consumed <= cut);
        if (cut >= kHeaderSize) CHECK(res.status == Status::Truncated);
        CHECK(r.ev.size() <= want.size());
        for (std::size_t i = 0; i < r.ev.size(); ++i) CHECK(r.ev[i] == want[i]);          // whatever was delivered is correct
    }
}
static void test_trailing_bytes_and_count_lies() {
    std::vector<Ev> want; std::size_t n = make_sample(want); Recorder r;
    CHECK(parse(g_buf, n + 5, r).status == Status::TrailingBytes);
    g_buf[3] = 5;  CHECK(parse(g_buf, n, r).status == Status::Truncated); g_buf[3] = 4;   // header claims 5 messages, only 4 are there
    g_buf[3] = 3;  CHECK(parse(g_buf, n, r).status == Status::TrailingBytes); g_buf[3] = 4; // claims fewer
}
static void test_bad_lengths() {
    std::vector<Ev> want; std::size_t n = make_sample(want); Recorder r;
    g_buf[kHeaderSize + 1] = 0;  CHECK(parse(g_buf, n, r).status == Status::BadLength);   // len 0 would loop forever in a careless parser
    g_buf[kHeaderSize + 1] = 1;  CHECK(parse(g_buf, n, r).status == Status::BadLength);
    g_buf[kHeaderSize + 1] = 16; CHECK(parse(g_buf, n, r).status == Status::BadLength);   // ADD must be 24
    g_buf[kHeaderSize + 1] = 255; CHECK(parse(g_buf, n, r).status == Status::Truncated);  // longer than what is left
}
static void test_unknown_type_skipped() {
    PacketBuilder b(g_buf, sizeof g_buf, 1, 1); b.add(Side::Buy, 1, 1, 1);
    std::size_t n = b.finish();
    g_buf[n] = 77; g_buf[n + 1] = 8; std::memset(g_buf + n + 2, 0, 6); n += 8; g_buf[3] = 2;      // append a type-77 message, 8 bytes long
    Recorder r; ParseResult res = parse(g_buf, n, r);
    CHECK(res.status == Status::Ok && res.msgs == 2 && res.unknown == 1 && r.ev.size() == 1);
}
static void test_unknown_type_needs_sane_length() {                                       // found by mutation testing: only known types were covered
    for (std::uint8_t bad : {0, 1}) {
        PacketBuilder b(g_buf, sizeof g_buf, 1, 1); b.add(Side::Buy, 1, 1, 1); std::size_t n = b.finish();
        g_buf[n] = 77; g_buf[n + 1] = bad; g_buf[3] = 2; n += 8; std::memset(g_buf + n - 6, 0, 6);
        Recorder r; ParseResult res = parse(g_buf, n, r);
        CHECK(res.status == Status::BadLength && res.msgs == 1);                          // the good message came through, the bad one stopped the walk
    }
}
static void test_zero_copy_and_zero_alloc() {
    std::vector<Ev> want; std::size_t n = make_sample(want);
    struct PtrCheck { const std::uint8_t *lo, *hi; int inside = 0, total = 0;
        void chk(const std::uint8_t* p) { ++total; if (p >= lo && p < hi) ++inside; }
        void on_add(AddView v) { chk(v.p); } void on_modify(ModifyView v) { chk(v.p); } void on_cancel(CancelView v) { chk(v.p); } } pc{g_buf, g_buf + n};
    parse(g_buf, n, pc); CHECK(pc.total == 4 && pc.inside == 4);                          // views point INTO the packet buffer
    Counter c; long before = g_news.load(); for (int i = 0; i < 1000; ++i) parse(g_buf, n, c); long after = g_news.load();
    CHECK(after == before && c.n == 4000);                                                // 1000 parses, 0 allocations
}
static void test_fuzz() {                                                                 // random and mutated input: must never crash or misreport
    std::mt19937_64 g(12345); long parsed_ok = 0, total = 0;
    auto check = [&](const std::uint8_t* p, std::size_t len) {
        std::vector<std::uint8_t> exact(p, p + len); Counter c; ParseResult r = parse(exact.data(), exact.size(), c); ++total;
        CHECK(r.consumed <= len);
        CHECK(long(r.msgs) - long(r.unknown) == c.n);                                    // every known message was delivered exactly once
        if (r.status == Status::Ok) { CHECK(r.consumed == len); ++parsed_ok; }
    };
    std::uint8_t rnd[400];
    for (int i = 0; i < 300000; ++i) {                                                    // 1) random bytes, half of them with a valid header start
        std::size_t len = g() % 400; for (std::size_t k = 0; k < len; ++k) rnd[k] = std::uint8_t(g());
        if (len >= 4 && (g() & 1)) { rnd[0] = 0x44; rnd[1] = 0x4D; rnd[2] = kVersion; rnd[3] = std::uint8_t(g() % 20); }
        check(rnd, len);
    }
    std::vector<Ev> want; std::size_t n = make_sample(want); std::vector<std::uint8_t> good(g_buf, g_buf + n);
    for (int i = 0; i < 300000; ++i) {                                                    // 2) a valid packet with 1-3 bytes changed, sometimes cut short
        auto p = good; for (int k = 0, m = 1 + int(g() % 3); k < m; ++k) p[g() % p.size()] = std::uint8_t(g());
        check(p.data(), (g() & 3) ? p.size() : g() % (p.size() + 1));
    }
    std::printf("[info] fuzz: %ld inputs, %ld accepted as fully valid, rest rejected cleanly\n", total, parsed_ok);
}

#ifdef BENCH
using clk = std::chrono::steady_clock;
static volatile std::uint64_t sink;
struct Msg { std::uint8_t kind, side; std::int32_t price; std::uint32_t qty; std::uint64_t id; };
struct VecHandler {                                  // the "easy" way: copy every message into an owned object, vector per packet
    std::vector<Msg>* out;
    void on_add(AddView v)       { out->push_back({1, std::uint8_t(v.side()), v.price(), v.qty(), v.order_id()}); }
    void on_modify(ModifyView v) { out->push_back({2, 0, 0, v.new_qty(), v.order_id()}); }
    void on_cancel(CancelView v) { out->push_back({3, 0, 0, 0, v.order_id()}); }
};
static void run_benchmarks() {
    constexpr int P = 4096; constexpr std::size_t STRIDE = 512;                             // 4096 different packets = 2 MB, cycled (not one packet repeated)
    std::vector<std::uint8_t> pool(P * STRIDE + 64); std::uint8_t* base = pool.data() + (64 - reinterpret_cast<std::uintptr_t>(pool.data()) % 64) % 64;
    std::vector<std::size_t> len(P); std::mt19937_64 g(5); long total_msgs = 0;
    for (int i = 0; i < P; ++i) {
        PacketBuilder b(base + i * STRIDE, STRIDE, std::uint32_t(i), 1000 + i); int m = 1 + int(g() % 20);
        for (int k = 0; k < m; ++k) { int t = int(g() % 10); if (t < 5) b.add(g() & 1 ? Side::Buy : Side::Sell, std::int32_t(g() % 20000), std::uint32_t(g() % 1000), g()); else if (t < 8) b.modify(g(), std::uint32_t(g() % 1000)); else b.cancel(g()); }
        len[i] = b.finish(); total_msgs += b.count();
    }
    const double avg_msgs = double(total_msgs) / P; const long N = 20'000'000;
    std::printf("packet pool: %d packets, avg %.1f messages, avg %.0f bytes each\n", P, avg_msgs, [&] { double s = 0; for (auto l : len) s += double(l); return s / P; }());

    auto run = [&](auto&& per_packet) { std::array<double, 5> v{}; for (double& x : v) { auto t0 = clk::now(); for (long i = 0; i < N; ++i) per_packet(int(i & (P - 1))); x = std::chrono::duration<double, std::nano>(clk::now() - t0).count() / double(N); } std::sort(v.begin(), v.end()); return v[2]; };
    Counter c;
    double zc = run([&](int i) { parse(base + std::size_t(i) * STRIDE, len[i], c); bench::clobber_memory(); });
    sink = c.sum;
    std::vector<Msg> out; out.reserve(32); VecHandler vh{&out};
    double cp = run([&](int i) { out.clear(); parse(base + std::size_t(i) * STRIDE, len[i], vh); bench::do_not_optimize(out.data()); });         // vector reused: copy cost only
    double al = run([&](int i) { std::vector<Msg> v; VecHandler h{&v}; parse(base + std::size_t(i) * STRIDE, len[i], h); bench::do_not_optimize(v.data()); });   // new vector per packet
    std::printf("zero-copy parse (handler sums fields)     : %6.1f ns/packet | %5.2f ns/message | %6.1f M messages/s\n", zc, zc / avg_msgs, avg_msgs / zc * 1e3);
    std::printf("copy into reused vector                   : %6.1f ns/packet | %5.2f ns/message\n", cp, cp / avg_msgs);
    std::printf("copy into NEW vector each packet (malloc) : %6.1f ns/packet | %5.2f ns/message   (%.1fx slower than zero-copy)\n", al, al / avg_msgs, al / zc);

    bench::Histogram h, floor_h; Counter c2;
    for (int i = 0; i < 100000; ++i) parse(base + std::size_t(i & (P - 1)) * STRIDE, len[i & (P - 1)], c2);                      // warm-up
    for (int i = 0; i < 1'000'000; ++i) { int k = i & (P - 1); std::uint64_t a = bench::tsc_begin(); parse(base + std::size_t(k) * STRIDE, len[k], c2); std::uint64_t b = bench::tsc_end(); h.record(bench::ticks_to_ns(b - a)); }
    for (int i = 0; i < 1'000'000; ++i) { std::uint64_t a = bench::tsc_begin(); std::uint64_t b = bench::tsc_end(); floor_h.record(bench::ticks_to_ns(b - a)); }
    sink = c2.sum; h.print("per-packet parse, timed one by one"); floor_h.print("timer floor (empty region)");
    std::printf("   => floor-corrected p50 ~ %llu ns, p99 ~ %llu ns per packet\n", (unsigned long long)(h.percentile(50) - floor_h.percentile(50)), (unsigned long long)(h.percentile(99) - floor_h.percentile(50)));
}
#endif

int main() {
    test_layout(); test_round_trip(); test_header_errors(); test_truncation_at_every_length(); test_trailing_bytes_and_count_lies();
    test_bad_lengths(); test_unknown_type_skipped(); test_unknown_type_needs_sane_length(); test_zero_copy_and_zero_alloc(); test_fuzz();
    if (g_fail) { std::printf("%d CHECK(s) FAILED\n", g_fail); return 1; }
    std::puts("[test] all 10 feed-parser tests passed");
#ifdef BENCH
    run_benchmarks();
#endif
}
