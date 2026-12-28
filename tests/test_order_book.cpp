// test_order_book.cpp - correctness of BookV1 and BookV2.
// The strongest test is the randomized DIFFERENTIAL test: V2 (fast, clever) must agree with V1 (slow, obvious)
// on the result code of every operation and on the whole book state, including on invalid operations.
#include <cstdlib>
#include <new>

#include "check.hpp"
#include "order_book.hpp"
#include "workload.hpp"

#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#pragma GCC diagnostic ignored "-Wstringop-overflow"
static std::size_t g_allocs = 0;                                 // counts every operator new, to prove "no allocation on the hot path"
void* operator new(std::size_t n) { ++g_allocs; if (void* p = std::malloc(n ? n : 1)) return p; throw std::bad_alloc(); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

using namespace ob;
constexpr Side B = Side::Buy, S = Side::Sell;
constexpr std::int32_t BASE = kDefaultBase;

template <class Book> void t_basic() {
    Book b(BASE, 4096, 1024);
    CHECK(!b.best_bid().valid && !b.best_ask().valid && b.order_count() == 0);
    CHECK(b.add(B, 100000, 10, 1) == Result::Ok);
    CHECK(b.add(B, 100000, 5, 2) == Result::Ok);
    CHECK(b.add(B, 99999, 7, 3) == Result::Ok);
    CHECK(b.add(S, 100002, 4, 4) == Result::Ok);
    CHECK(b.add(S, 100003, 9, 5) == Result::Ok);
    CHECK(b.best_bid().valid && b.best_bid().price == 100000 && b.best_bid().qty == 15);
    CHECK(b.best_ask().valid && b.best_ask().price == 100002 && b.best_ask().qty == 4);
    CHECK(b.order_count() == 5);
    CHECK(b.modify(1, 3) == Result::Ok);                         // 10 -> 3 : level 100000 = 3 + 5
    CHECK(b.best_bid().qty == 8);
    CHECK(b.modify(1, 20) == Result::Ok);                        // increase works too
    CHECK(b.best_bid().qty == 25);
    CHECK(b.cancel(1) == Result::Ok && b.cancel(2) == Result::Ok);
    CHECK(b.best_bid().price == 99999 && b.best_bid().qty == 7); // best bid moved down
    CHECK(b.cancel(4) == Result::Ok);
    CHECK(b.best_ask().price == 100003 && b.best_ask().qty == 9);
    CHECK(b.order_count() == 2);
    CHECK(b.cancel(3) == Result::Ok && b.cancel(5) == Result::Ok);
    CHECK(!b.best_bid().valid && !b.best_ask().valid && b.order_count() == 0);
}

template <class Book> void t_rejects() {
    Book b(BASE, 4096, 1024);
    CHECK(b.add(B, 100000, 0, 1) == Result::BadQty);
    CHECK(b.add(B, BASE - 1, 5, 1) == Result::OutOfRange);
    CHECK(b.add(B, BASE + 4096, 5, 1) == Result::OutOfRange);
    CHECK(b.add(B, BASE, 5, 1) == Result::Ok);                   // first and last valid tick
    CHECK(b.add(S, BASE + 4095, 5, 2) == Result::Ok);
    CHECK(b.add(B, 100000, 5, 1) == Result::Duplicate);          // same id again, even at another price/side
    CHECK(b.add(S, 100001, 5, 2) == Result::Duplicate);
    CHECK(b.modify(99, 5) == Result::Unknown);
    CHECK(b.cancel(99) == Result::Unknown);
    CHECK(b.cancel(1) == Result::Ok);
    CHECK(b.cancel(1) == Result::Unknown);                       // double cancel
    CHECK(b.modify(1, 5) == Result::Unknown);                    // modify after cancel
    CHECK(b.modify(2, 0) == Result::Ok);                         // modify to 0 == cancel
    CHECK(b.order_count() == 0 && !b.best_ask().valid);
    CHECK(b.add(B, 100000, 5, 1) == Result::Ok);                 // an id can be reused after it is gone
}

// Bitmap edge cases: word boundaries (63/64), first and last tick, summary-word maintenance.
template <class Book> void t_bitmap_edges() {
    Book b(BASE, 4096, 1024);
    const int idxs[] = {0, 1, 62, 63, 64, 65, 127, 128, 4031, 4032, 4094, 4095};
    std::uint64_t id = 1;
    for (int i : idxs) { CHECK(b.add(B, BASE + i, 1, id++) == Result::Ok); CHECK(b.add(S, BASE + i, 1, id++) == Result::Ok); }
    CHECK(b.best_bid().price == BASE + 4095 && b.best_ask().price == BASE + 0);
    // remove from the outside in; the best price must follow exactly
    for (std::size_t k = 0; k < sizeof idxs / sizeof *idxs; ++k) {
        std::int32_t hi = BASE + idxs[sizeof idxs / sizeof *idxs - 1 - k], lo = BASE + idxs[k];
        CHECK(b.best_bid().valid && b.best_bid().price == hi);
        CHECK(b.best_ask().valid && b.best_ask().price == lo);
        std::uint64_t bid_id = 1 + 2 * (sizeof idxs / sizeof *idxs - 1 - k), ask_id = 2 + 2 * k;
        CHECK(b.cancel(bid_id) == Result::Ok); CHECK(b.cancel(ask_id) == Result::Ok);
    }
    CHECK(!b.best_bid().valid && !b.best_ask().valid && b.order_count() == 0);
}

// Hash-table stress on a TINY table so probe chains, wrap-around and backward-shift deletion are exercised constantly.
void t_hash_stress_small_table() {
    BookV2 v2(BASE, 4096, 48); BookV1 v1(BASE, 4096);            // 48 live orders -> 128 slots
    wl::SplitMix64 rng(7); std::vector<std::uint64_t> live; std::uint64_t next_id = 1;
    for (int step = 0; step < 400000; ++step) {
        bool add = live.size() < 8 || (live.size() < 48 && rng.uniform() < 0.5);
        if (add) { std::uint64_t id = wl::mix64(next_id++); std::int32_t p = BASE + 100 + std::int32_t(rng.below(40)); Side s = (rng.next() & 1) ? B : S; std::uint32_t q = 1 + rng.below(9);
                   CHECK(v2.add(s, p, q, id) == v1.add(s, p, q, id)); live.push_back(id); }
        else { std::size_t k = rng.below(std::uint32_t(live.size())); std::uint64_t id = live[k];
               if (rng.next() & 1) { CHECK(v2.cancel(id) == v1.cancel(id)); live[k] = live.back(); live.pop_back(); }
               else { std::uint32_t q = 1 + rng.below(9); CHECK(v2.modify(id, q) == v1.modify(id, q)); } }
        if ((step & 255) == 0) CHECK(digest(v1) == digest(v2));
        if (g_failures) return;
    }
    CHECK(digest(v1) == digest(v2));
    // every live id must still be findable (a broken backward shift would "lose" entries)
    for (std::uint64_t id : live) CHECK(v2.modify(id, 1) == Result::Ok);
}

void t_full_table() {
    BookV2 b(BASE, 4096, 64);                                    // exactly 64 live orders allowed
    for (std::uint64_t i = 1; i <= 64; ++i) CHECK(b.add(B, 100000, 1, i) == Result::Ok);
    CHECK(b.add(B, 100000, 1, 65) == Result::Full);
    CHECK(b.order_count() == 64);
    CHECK(b.cancel(7) == Result::Ok);
    CHECK(b.add(B, 100000, 1, 65) == Result::Ok);                // space again
    CHECK(b.order_count() == 64);
}

// V2 must agree with V1 on EVERY result code and on the whole state, over a long random stream with ~6% deliberately invalid operations.
void t_differential() {
    for (std::uint64_t seed : {1ull, 2ull, 3ull}) {
        wl::Config cfg; cfg.seed = seed; cfg.target_live = 5000 + 4000 * std::uint32_t(seed);
        auto ev = wl::generate(600000, cfg);
        BookV1 v1(BASE, 4096); BookV2 v2(BASE, 4096, 1u << 17);   // big enough that Full never happens (V1 has no capacity limit)
        wl::SplitMix64 rng(seed * 99); std::uint64_t checked = 0, bad_seen = 0;
        for (std::size_t i = 0; i < ev.size(); ++i) {
            wl::Event e = ev[i];
            if (rng.below(100) < 6) {                             // inject an invalid operation
                switch (rng.below(5)) {
                    case 0: e.type = feed::kTypeAdd; e.qty = 0; e.price = 100000; e.id = 0xABCD0000ull + i; break;        // BadQty
                    case 1: e.type = feed::kTypeAdd; e.qty = 5; e.price = (rng.next() & 1) ? BASE - 1 - std::int32_t(rng.below(50)) : BASE + 4096 + std::int32_t(rng.below(50)); e.id = 0xABCD0000ull + i; break;  // OutOfRange
                    case 2: e.type = feed::kTypeCancel; e.id = 0xDEAD000000ull + i; break;                             // Unknown
                    case 3: e.type = feed::kTypeModify; e.id = 0xDEAD000000ull + i; e.qty = 3; break;                  // Unknown
                    default: e.type = feed::kTypeAdd; e.qty = 4; e.price = 100000; e.id = ev[rng.below(std::uint32_t(i + 1))].id; break;   // maybe Duplicate
                }
            }
            Result r1 = wl::apply(v1, e), r2 = wl::apply(v2, e);
            CHECK(r1 == r2);
            if (r1 != Result::Ok) ++bad_seen;
            Best a1 = v1.best_bid(), a2 = v2.best_bid(), b1 = v1.best_ask(), b2 = v2.best_ask();
            CHECK(a1.valid == a2.valid && (!a1.valid || (a1.price == a2.price && a1.qty == a2.qty)));
            CHECK(b1.valid == b2.valid && (!b1.valid || (b1.price == b2.price && b1.qty == b2.qty)));
            CHECK(v1.order_count() == v2.order_count());
            if (i % 997 == 0) { CHECK(digest(v1) == digest(v2)); ++checked; }
            if (g_failures) { std::fprintf(stderr, "  diverged at event %zu (seed %llu)\n", i, (unsigned long long)seed); return; }
        }
        CHECK(digest(v1) == digest(v2)); CHECK(bad_seen > 10000); CHECK(checked > 500);
    }
}

// The same events delivered as wire packets through feed::parse give the same book as applying them directly.
void t_through_parser() {
    auto ev = wl::generate(200000); auto cap = wl::packetize(ev);
    BookV1 direct(BASE, 4096); for (auto& e : ev) wl::apply(direct, e);
    BookV2 b2(BASE, 4096, 1u << 15); BookHandler<BookV2> h(b2); std::uint64_t msgs = 0;
    for (std::size_t i = 0; i < cap.packets(); ++i) { auto r = feed::parse(cap.packet(i), cap.len[i], h); CHECK(r.status == feed::Status::Ok); msgs += r.msgs; }
    CHECK(msgs == ev.size() && cap.messages == ev.size());
    CHECK(h.rejected() == 0);
    CHECK(digest(b2) == digest(direct));
}

// No allocation after the constructor: the heart of "allocation-free hot path".
void t_no_alloc_hot_path() {
    auto ev = wl::generate(400000);
    BookV2 b(BASE, 4096, 1u << 15);
    std::size_t before = g_allocs;
    for (auto& e : ev) wl::apply(b, e);
    CHECK(g_allocs == before);                                   // V2: zero allocations over 400k operations
    BookV1 r(BASE, 4096); before = g_allocs;
    for (auto& e : ev) wl::apply(r, e);
    CHECK(g_allocs > before + 10000);                            // sanity: the counter works, and V1 really does allocate
    std::printf("[V2 allocs: 0, V1 allocs: %zu] ", g_allocs - before);
}

void t_generator_is_valid_and_deterministic() {
    auto a = wl::generate(50000), b = wl::generate(50000);
    auto same = [](const wl::Event& x, const wl::Event& y) { return x.type == y.type && x.side == y.side && x.qty == y.qty && x.price == y.price && x.id == y.id; };
    bool eq = a.size() == b.size(); for (std::size_t i = 0; eq && i < a.size(); ++i) eq = same(a[i], b[i]);
    CHECK(eq);
    BookV1 v(BASE, 4096); std::uint64_t bad = 0; for (auto& e : a) bad += wl::apply(v, e) != Result::Ok;
    CHECK(bad == 0);                                             // a valid stream produces no rejects
    wl::Config c2; c2.seed = 2; auto d = wl::generate(50000, c2);
    bool diff = false; for (std::size_t i = 0; i < a.size(); ++i) diff |= !same(a[i], d[i]);
    CHECK(diff);                                                 // a different seed gives a different stream
}

void t_capture_roundtrip() {
    auto ev = wl::generate(20000); auto cap = wl::packetize(ev);
    CHECK(wl::save_capture(cap, "/tmp/_ob_test.mdf"));
    wl::Capture back; std::string err; CHECK(wl::load_capture("/tmp/_ob_test.mdf", back, err));
    CHECK(back.packets() == cap.packets() && back.messages == cap.messages && back.data == cap.data);
    for (std::size_t i = 0; i < cap.packets(); ++i) CHECK(cap.len[i] <= feed::kMaxPacket);
    CHECK(!wl::load_capture("/nonexistent/file", back, err));
    std::remove("/tmp/_ob_test.mdf");
}

int main() {
    std::printf("test_order_book\n");
    RUN(t_basic<BookV1>);          RUN(t_basic<BookV2>);
    RUN(t_rejects<BookV1>);        RUN(t_rejects<BookV2>);
    RUN(t_bitmap_edges<BookV1>);   RUN(t_bitmap_edges<BookV2>);
    RUN(t_hash_stress_small_table);
    RUN(t_full_table);
    RUN(t_differential);
    RUN(t_through_parser);
    RUN(t_no_alloc_hot_path);
    RUN(t_generator_is_valid_and_deterministic);
    RUN(t_capture_roundtrip);
    FINISH("test_order_book");
}
