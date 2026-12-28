// test_spsc.cpp - correctness of the queues. Build normally for the functional tests, and with -fsanitize=thread (make tsan)
// to prove there is no data race. With -DBROKEN_ORDERING the ring uses relaxed orders only: ThreadSanitizer MUST report a race
// (that run is an expected failure; "make tsan-negative" checks that it fails).
#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

#include "affinity.hpp"
#include "check.hpp"
#include "spsc_ring.hpp"

// A payload bigger than a word, so a half-published slot would be visible as a torn read: every field is derived from seq.
struct Msg { std::uint64_t seq, a, b, c; char pad[32]; };
static inline Msg make(std::uint64_t i) { Msg m{}; m.seq = i; m.a = i * 3 + 1; m.b = ~i; m.c = i ^ 0xA5A5A5A5A5A5A5A5ull; return m; }
static inline bool valid(const Msg& m) { return m.a == m.seq * 3 + 1 && m.b == ~m.seq && m.c == (m.seq ^ 0xA5A5A5A5A5A5A5A5ull); }

#ifdef BROKEN_ORDERING
using Ring = q::SpscRing<Msg, q::Relaxed>;
#else
using Ring = q::SpscRing<Msg>;
#endif

void t_single_thread_semantics() {
    q::SpscRing<int> r(8);
    int x = 0; CHECK(!r.pop(x));                                     // empty
    for (int i = 0; i < 8; ++i) CHECK(r.push(i));
    CHECK(!r.push(99));                                          // full: exactly capacity items fit
    for (int i = 0; i < 8; ++i) { CHECK(r.pop(x)); CHECK(x == i); }   // FIFO order
    CHECK(!r.pop(x));
    for (int round = 0; round < 1000; ++round) {                 // wrap around the ring many times (indices run far past capacity)
        for (int i = 0; i < 5; ++i) CHECK(r.push(round * 10 + i));
        for (int i = 0; i < 5; ++i) { CHECK(r.pop(x)); CHECK(x == round * 10 + i); }
    }
    CHECK(!r.closed()); r.close(); CHECK(r.closed());
}

void t_claim_commit_in_place() {
    q::SpscRing<Msg> r(4);
    Msg* s = r.claim(); CHECK(s != nullptr); *s = make(7);
    CHECK(r.peek() == nullptr);                                  // not visible until commit()
    CHECK(r.claim() == s);                                       // claim() twice without commit gives the same slot
    r.commit();
    Msg* p = r.peek(); CHECK(p == s && p->seq == 7 && valid(*p));// in place: the consumer sees the SAME memory (zero-copy)
    CHECK(r.peek() == p);                                        // peek() does not consume
    r.release(); CHECK(r.peek() == nullptr);
}

void t_capacity_must_be_power_of_two() {
    bool threw = false; try { q::SpscRing<int> r(12); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
}

void t_alignment_no_false_sharing() {
    q::SpscRing<Msg> r(16);
    Msg* s = r.claim(); CHECK(reinterpret_cast<std::uintptr_t>(s) % 64 == 0);   // storage is cache-line aligned
    CHECK(alignof(q::SpscRing<Msg>) >= 64);
}

// Run a queue with real threads and verify: nothing lost, nothing duplicated, order kept, no torn payloads.
template <class Queue> void run_two_threads(std::size_t cap, std::uint64_t n, bool pin) {
    Queue r(cap); std::uint64_t got = 0, bad_order = 0, torn = 0;
    int cpu_p = -1, cpu_c = -1; if (pin) { auto pr = affinity::default_core_pair(); cpu_p = pr.first; cpu_c = pr.second; }
    std::thread cons([&] {
        if (pin) affinity::pin_this_thread(cpu_c);
        for (;;) {
            Msg* m = r.peek();
            if (!m) { if (r.closed()) { m = r.peek(); if (!m) break; } else continue; }
            if (m->seq != got) ++bad_order;
            if (!valid(*m)) ++torn;
            ++got; r.release();
        }
    });
    std::thread prod([&] {
        if (pin) affinity::pin_this_thread(cpu_p);
        for (std::uint64_t i = 0; i < n; ++i) { Msg* s; while (!(s = r.claim())) {} *s = make(i); r.commit(); }
        r.close();
    });
    prod.join(); cons.join();
    CHECK(got == n); CHECK(bad_order == 0); CHECK(torn == 0);
}
void t_two_threads_small_ring()  { run_two_threads<Ring>(2, 300000, false); }             // tiny ring: constantly full/empty, stresses the refresh path
void t_two_threads_medium_ring() { run_two_threads<Ring>(64, 1000000, false); }
void t_two_threads_pinned()      { run_two_threads<Ring>(1024, 1000000, true); }
#ifndef BROKEN_ORDERING
void t_mutex_ring_two_threads()  { run_two_threads<q::MutexRing<Msg>>(64, 200000, false); }
void t_cv_ring_two_threads()     { run_two_threads<q::CvRing<Msg>>(64, 100000, false); }
void t_cv_ring_close_wakes_sleeper() {
    q::CvRing<int> r(4); std::atomic<bool> woke{false};
    std::thread t([&] { int* p = r.peek(); woke = (p == nullptr); });                 // sleeps: queue empty
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); CHECK(!woke);
    r.close(); t.join(); CHECK(woke);
}
#endif

int main() {
#ifdef BROKEN_ORDERING
    std::printf("test_spsc (BROKEN_ORDERING: relaxed only; ThreadSanitizer is EXPECTED to report a data race)\n");
    RUN(t_two_threads_medium_ring);
    FINISH("test_spsc[broken]");
#else
    std::printf("test_spsc\n");
    RUN(t_single_thread_semantics);
    RUN(t_claim_commit_in_place);
    RUN(t_capacity_must_be_power_of_two);
    RUN(t_alignment_no_false_sharing);
    RUN(t_two_threads_small_ring);
    RUN(t_two_threads_medium_ring);
    RUN(t_two_threads_pinned);
    RUN(t_mutex_ring_two_threads);
    RUN(t_cv_ring_two_threads);
    RUN(t_cv_ring_close_wakes_sleeper);
    FINISH("test_spsc");
#endif
}
