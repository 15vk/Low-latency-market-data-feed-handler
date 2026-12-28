// pipeline.cpp - the market-data pipeline: receiver thread -> lock-free SPSC ring -> strategy thread.
//
//   receiver thread (core A)                      strategy thread (core B)
//   -------------------------                     -------------------------
//   replay: copy next packet from a capture       peek() the oldest slot (zero-copy, in place)
//   udp:    recvfrom() straight INTO a ring slot  feed::parse() -> order book update -> top-of-book "signal"
//   stamp rx time, commit()                       stamp done time, release(); record latencies
//
// Latencies (all in the strategy thread, TSC based, per packet):
//   e2e          = done - rx            packet in the receiver  -> book updated
//   queue        = peek - rx            time spent waiting in the ring
//   proc         = done - peek          parse + book + signal
//   e2e_intended = done - intended      replay mode with --rate: measured from when the packet SHOULD have been sent
//                                       (corrects coordinated omission: if the receiver blocks on a full ring, the delay still counts)
//   wire_age     = wall - header.ts_ns  udp mode: from the sender's intended timestamp to receipt (includes sender and kernel delay)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <ctime>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "affinity.hpp"
#include "bench.hpp"
#include "envinfo.hpp"
#include "feed.hpp"
#include "json_out.hpp"
#include "order_book.hpp"
#include "spsc_ring.hpp"
#include "workload.hpp"

using u64 = std::uint64_t; using u32 = std::uint32_t;

struct alignas(64) Slot { u64 rx_ticks = 0, intended_ticks = 0, wall_ns = 0; u32 len = 0, pad = 0; std::uint8_t data[feed::kMaxPacket]; };
static_assert(sizeof(Slot) % 64 == 0);

static inline u64 now_ticks() { unsigned a; return __rdtscp(&a); }
static inline u64 wall_ns() { timespec ts; clock_gettime(CLOCK_REALTIME, &ts); return u64(ts.tv_sec) * 1000000000ull + u64(ts.tv_nsec); }

struct Opts {
    std::string mode = "replay", queue = "spsc", book = "v2", capture, out, samples_csv, hist_csv, bind = "127.0.0.1", poll = "spin", label;
    u64 events = 2000000, seed = 1, rate = 0, warmup = 5000, samples_max = 2000000, stall_every = 0, stall_us = 0, idle_ms = 700, duration_s = 0;
    int ring = 1024, rx_cpu = -2, strat_cpu = -2, port = 9000, rcvbuf = 8 << 20; bool no_pin = false, rt = false, quiet = false;
    std::int32_t base = ob::kDefaultBase; u32 levels = ob::kDefaultLevels; u32 max_orders = 1u << 17;
};
[[noreturn]] static void usage(int code) {
    std::fprintf(code ? stderr : stdout,
        "usage: pipeline [options]\n"
        "  --mode replay|udp        replay: feed packets from memory (default); udp: receive on a UDP socket\n"
        "  --events N               replay: number of synthetic events to generate (default 2000000)   --seed S\n"
        "  --capture FILE           replay: read packets from an MDF1 capture instead; udp: reference capture to verify the final book\n"
        "  --rate PPS               replay pacing in packets/s (0 = as fast as possible = throughput run; >0 = latency run)\n"
        "  --queue spsc|mutex|cv    queue between the threads (default spsc)      --ring N   slots, power of two (default 1024)\n"
        "  --book v1|v2             order book implementation (default v2)\n"
        "  --rx-cpu C --strat-cpu C --no-pin   core pinning (default: two CPUs on different physical cores)     --rt  try SCHED_FIFO\n"
        "  --warmup N               packets ignored in the histograms (default 5000)\n"
        "  --stall-every N --stall-us U   inject a U-microsecond stall in the strategy thread every N packets (coordinated-omission demo)\n"
        "  --port P --bind IP --poll spin|epoll|block --idle-ms MS --duration-s S --rcvbuf BYTES   (udp mode)\n"
        "  --out FILE.json  --samples FILE.csv  --samples-max N  --hist FILE.csv  --label TEXT  --quiet\n");
    std::exit(code);
}
static Opts parse_args(int argc, char** argv) {
    Opts o;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto nx = [&]() -> const char* { if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", a.c_str()); usage(2); } return argv[++i]; };
        if (a == "--mode") o.mode = nx(); else if (a == "--events") o.events = std::stoull(nx()); else if (a == "--seed") o.seed = std::stoull(nx());
        else if (a == "--capture") o.capture = nx(); else if (a == "--rate") o.rate = std::stoull(nx()); else if (a == "--queue") o.queue = nx(); else if (a == "--ring") o.ring = std::stoi(nx());
        else if (a == "--book") o.book = nx(); else if (a == "--rx-cpu") o.rx_cpu = std::stoi(nx()); else if (a == "--strat-cpu") o.strat_cpu = std::stoi(nx());
        else if (a == "--no-pin") o.no_pin = true; else if (a == "--rt") o.rt = true; else if (a == "--warmup") o.warmup = std::stoull(nx());
        else if (a == "--stall-every") o.stall_every = std::stoull(nx()); else if (a == "--stall-us") o.stall_us = std::stoull(nx());
        else if (a == "--port") o.port = std::stoi(nx()); else if (a == "--bind") o.bind = nx(); else if (a == "--poll") o.poll = nx(); else if (a == "--idle-ms") o.idle_ms = std::stoull(nx());
        else if (a == "--duration-s") o.duration_s = std::stoull(nx()); else if (a == "--rcvbuf") o.rcvbuf = std::stoi(nx());
        else if (a == "--out") o.out = nx(); else if (a == "--samples") o.samples_csv = nx(); else if (a == "--samples-max") o.samples_max = std::stoull(nx());
        else if (a == "--hist") o.hist_csv = nx(); else if (a == "--label") o.label = nx(); else if (a == "--quiet") o.quiet = true;
        else if (a == "-h" || a == "--help") usage(0); else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); usage(2); }
    }
    if (o.mode != "replay" && o.mode != "udp") { std::fprintf(stderr, "bad --mode\n"); usage(2); }
    if (o.queue != "spsc" && o.queue != "mutex" && o.queue != "cv") { std::fprintf(stderr, "bad --queue\n"); usage(2); }
    if (o.book != "v1" && o.book != "v2") { std::fprintf(stderr, "bad --book\n"); usage(2); }
    if (o.poll != "spin" && o.poll != "epoll" && o.poll != "block") { std::fprintf(stderr, "bad --poll\n"); usage(2); }
    if (!q::is_pow2(std::size_t(o.ring))) { std::fprintf(stderr, "--ring must be a power of two\n"); usage(2); }
    return o;
}

struct Sample { u32 t_us, e2e_ns, e2e_int_ns, seq; };

// What the strategy thread learns. Written by that thread only; read by main after join().
struct Stats {
    bench::Histogram e2e, e2e_intended, queue, proc, wire_age;
    u64 packets = 0, msgs = 0, bytes = 0, parse_errors = 0, gaps = 0, reordered = 0, neg_deltas = 0, unknown_msgs = 0, proc_ticks = 0;
    u64 first_rx = 0, last_done = 0; std::int64_t signal = 0;
    std::array<u64, ob::kResultCount> add_res{}, mod_res{}, can_res{};
    std::vector<Sample> samples; u64 samples_dropped = 0;
};
struct ProdStats { u64 packets = 0, full_stalls = 0, ring_full_drops = 0, oversize = 0, recv_errors = 0, rcvbuf_actual = 0, empty_polls = 0; double stall_wait_s = 0; };

// ------------------------------------------------------------------------------------------------ strategy thread
template <class Queue, class Book>
static void strategy_thread(Queue& q, Book& book, const Opts& o, Stats& st, int cpu, u64 t_zero, double ns_per_tick) {
    if (cpu >= 0 && !affinity::pin_this_thread(cpu)) std::fprintf(stderr, "warning: could not pin strategy thread to cpu %d\n", cpu);
    ob::BookHandler<Book> h(book);
    u64 last_seq = 0; bool have_seq = false; const u64 warm = o.warmup; const u64 stall_ticks = u64(double(o.stall_us) * 1000.0 / ns_per_tick);
    auto ns = [&](u64 t) { return u64(double(t) * ns_per_tick + 0.5); };
    for (;;) {
        Slot* s = q.peek();
        if (!s) { if (q.closed()) { s = q.peek(); if (!s) break; } else { _mm_pause(); continue; } }
        const u64 t_peek = now_ticks();
        feed::ParseResult r = feed::parse(s->data, s->len, h);
        ob::Best bb = book.best_bid(), ba = book.best_ask();                     // the "strategy": read top of book
        if (bb.valid && ba.valid) st.signal += std::int64_t(ba.price) - bb.price;
        const u64 t_done = now_ticks();

        if (st.packets == 0) st.first_rx = s->rx_ticks;
        st.last_done = t_done; st.proc_ticks += t_done - t_peek;
        ++st.packets; st.msgs += r.msgs; st.bytes += s->len; st.unknown_msgs += r.unknown;
        if (r.status != feed::Status::Ok) ++st.parse_errors;
        if (r.seq) {                                                              // sequence tracking: a jump forward = lost datagrams
            if (!have_seq) { have_seq = true; last_seq = r.seq; }
            else if (r.seq == last_seq + 1) last_seq = r.seq;
            else if (r.seq > last_seq + 1) { st.gaps += r.seq - last_seq - 1; last_seq = r.seq; }
            else ++st.reordered;
        }
        if (st.packets > warm) {
            if (t_done < s->rx_ticks || t_peek < s->rx_ticks) ++st.neg_deltas;
            u64 e2e = t_done > s->rx_ticks ? t_done - s->rx_ticks : 0, qd = t_peek > s->rx_ticks ? t_peek - s->rx_ticks : 0;
            u64 ei = t_done > s->intended_ticks ? t_done - s->intended_ticks : 0;
            u64 e2e_ns = ns(e2e), ei_ns = ns(ei);
            st.e2e.record(e2e_ns); st.e2e_intended.record(ei_ns); st.queue.record(ns(qd)); st.proc.record(ns(t_done - t_peek));
            if (s->wall_ns && r.ts_ns > 100000000000000000ull && s->wall_ns > r.ts_ns) st.wire_age.record(s->wall_ns - r.ts_ns);
            if (st.samples.size() < st.samples.capacity()) st.samples.push_back({u32(ns(s->rx_ticks - t_zero) / 1000), u32(std::min<u64>(e2e_ns, 0xFFFFFFFFull)), u32(std::min<u64>(ei_ns, 0xFFFFFFFFull)), r.seq});
            else ++st.samples_dropped;
        }
        q.release();
        if (o.stall_every && st.packets % o.stall_every == 0) { u64 until = now_ticks() + stall_ticks; while (now_ticks() < until) _mm_pause(); }   // injected hiccup
    }
    for (std::size_t i = 0; i < ob::kResultCount; ++i) { st.add_res[i] = h.add_res[i]; st.mod_res[i] = h.mod_res[i]; st.can_res[i] = h.can_res[i]; }
}

// ------------------------------------------------------------------------------------------------ receiver thread: replay
template <class Queue>
static void replay_thread(Queue& q, const wl::Capture& cap, const Opts& o, ProdStats& ps, int cpu, u64 start_ticks, double ns_per_tick) {
    if (cpu >= 0 && !affinity::pin_this_thread(cpu)) std::fprintf(stderr, "warning: could not pin receiver thread to cpu %d\n", cpu);
    const double interval = o.rate ? 1e9 / double(o.rate) / ns_per_tick : 0.0;      // ticks between packets
    for (std::size_t i = 0; i < cap.packets(); ++i) {
        u64 intended = 0;
        if (o.rate) { intended = start_ticks + u64(double(i) * interval); while (now_ticks() < intended) _mm_pause(); }
        Slot* s; u64 spins = 0; while (!(s = q.claim())) { _mm_pause(); ++spins; }
        if (spins) ++ps.full_stalls;
        s->rx_ticks = now_ticks(); s->intended_ticks = o.rate ? intended : s->rx_ticks; s->wall_ns = 0;
        s->len = cap.len[i]; std::memcpy(s->data, cap.packet(i), cap.len[i]);       // stands in for the kernel's copy into the user buffer
        q.commit(); ++ps.packets;
    }
    q.close();
}

// ------------------------------------------------------------------------------------------------ receiver thread: UDP
template <class Queue>
static void udp_thread(Queue& q, const Opts& o, ProdStats& ps, int cpu, std::atomic<bool>& failed) {
    if (cpu >= 0 && !affinity::pin_this_thread(cpu)) std::fprintf(stderr, "warning: could not pin receiver thread to cpu %d\n", cpu);
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { std::perror("socket"); failed = true; q.close(); return; }
    int one = 1; setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &o.rcvbuf, sizeof o.rcvbuf);
    int got = 0; socklen_t gl = sizeof got; getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &got, &gl); ps.rcvbuf_actual = u64(got);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(std::uint16_t(o.port));
    if (inet_pton(AF_INET, o.bind.c_str(), &a.sin_addr) != 1) { std::fprintf(stderr, "bad --bind address\n"); failed = true; ::close(fd); q.close(); return; }
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { std::perror("bind"); failed = true; ::close(fd); q.close(); return; }
    int flags = fcntl(fd, F_GETFL, 0); int ep = -1;
    if (o.poll == "block") { timeval tv{0, 50000}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); }
    else { fcntl(fd, F_SETFL, flags | O_NONBLOCK); }
    if (o.poll == "epoll") { ep = epoll_create1(0); epoll_event ev{}; ev.events = EPOLLIN; ev.data.fd = fd; epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev); }
    std::fprintf(stderr, "udp: listening on %s:%d (poll=%s, rcvbuf=%d)\n", o.bind.c_str(), o.port, o.poll.c_str(), got);

    std::uint8_t scratch[feed::kMaxPacket + 64];
    using clk = std::chrono::steady_clock; auto t_start = clk::now(), t_last = t_start; bool any = false;
    for (u64 spin = 0;; ++spin) {
        if ((spin & 1023) == 0 || o.poll != "spin") {                                // stop conditions (cheap: checked every 1024 spins in spin mode)
            auto now = clk::now();
            if (o.duration_s && now - t_start > std::chrono::seconds(o.duration_s)) break;
            if (any && now - t_last > std::chrono::milliseconds(o.idle_ms)) break;
            if (!any && now - t_start > std::chrono::seconds(o.duration_s ? o.duration_s : 30)) { std::fprintf(stderr, "udp: no packet within the start timeout\n"); break; }
        }
        if (ep >= 0) { epoll_event ev; int n = epoll_wait(ep, &ev, 1, 20); if (n <= 0) { ++ps.empty_polls; continue; } }
        Slot* s = q.claim();
        std::uint8_t* dst = s ? s->data : scratch;
        ssize_t n = ::recvfrom(fd, dst, feed::kMaxPacket, MSG_TRUNC, nullptr, nullptr);        // lands IN the ring slot: no second copy
        if (n < 0) { if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) ++ps.recv_errors; ++ps.empty_polls; _mm_pause(); continue; }
        u64 rx = now_ticks(); u64 wall = wall_ns();
        any = true; t_last = clk::now(); ++ps.packets;
        if (std::size_t(n) > feed::kMaxPacket) { ++ps.oversize; continue; }                    // truncated datagram: drop
        if (!s) { ++ps.ring_full_drops; continue; }                                            // ring full: drop, like a real receiver that cannot keep up
        s->rx_ticks = rx; s->intended_ticks = rx; s->wall_ns = wall; s->len = u32(n); q.commit();
    }
    if (ep >= 0) ::close(ep);
    ::close(fd); q.close();
}

// ------------------------------------------------------------------------------------------------ output
static void write_stats_json(JsonWriter& j, const Opts& o, const Stats& st, const ProdStats& ps, double elapsed_s, u64 digest_expected, u64 digest_actual, bool have_ref,
                             int rx_cpu, int strat_cpu, double ns_per_tick, u64 gen_packets, u64 gen_msgs) {
    envinfo::write(j);
    j.begin_object("config");
    j.kv("label", o.label); j.kv("mode", o.mode); j.kv("queue", o.queue); j.kv("book", o.book); j.kv("ring_slots", o.ring); j.kv("rate_pps", o.rate);
    j.kv("events_requested", o.mode == "replay" ? o.events : u64(0)); j.kv("capture", o.capture); j.kv("warmup_packets", o.warmup);
    j.kv("rx_cpu", rx_cpu); j.kv("strategy_cpu", strat_cpu); j.kv("stall_every", o.stall_every); j.kv("stall_us", o.stall_us);
    j.kv("poll", o.mode == "udp" ? o.poll : std::string("n/a")); j.end_object();
    j.begin_object("counts");
    j.kv("packets_processed", st.packets); j.kv("messages_processed", st.msgs); j.kv("bytes", st.bytes); j.kv("parse_errors", st.parse_errors);
    j.kv("lost_datagrams_by_seq_gap", st.gaps); j.kv("reordered", st.reordered); j.kv("unknown_message_types", st.unknown_msgs);
    j.kv("receiver_packets", ps.packets); j.kv("ring_full_stalls", ps.full_stalls); j.kv("ring_full_drops", ps.ring_full_drops); j.kv("oversize_datagrams", ps.oversize);
    j.kv("recv_errors", ps.recv_errors); j.kv("rcvbuf_bytes", ps.rcvbuf_actual); j.kv("negative_latency_samples", st.neg_deltas); j.kv("latency_samples_recorded", st.e2e.count());
    u64 rej = 0; for (std::size_t i = 1; i < ob::kResultCount; ++i) rej += st.add_res[i] + st.mod_res[i] + st.can_res[i];
    j.kv("rejected_book_operations", rej); j.kv("samples_dropped_over_cap", st.samples_dropped); j.end_object();
    const double procs = double(st.proc_ticks) * ns_per_tick * 1e-9;
    j.begin_object("throughput");
    j.kv("elapsed_s", elapsed_s); j.kv("packets_per_s", elapsed_s > 0 ? double(st.packets) / elapsed_s : 0.0); j.kv("messages_per_s", elapsed_s > 0 ? double(st.msgs) / elapsed_s : 0.0);
    j.kv("avg_messages_per_packet", st.packets ? double(st.msgs) / double(st.packets) : 0.0); j.kv("avg_packet_bytes", st.packets ? double(st.bytes) / double(st.packets) : 0.0);
    j.kv("strategy_busy_ns_per_packet", st.packets ? procs * 1e9 / double(st.packets) : 0.0); j.kv("strategy_busy_ns_per_message", st.msgs ? procs * 1e9 / double(st.msgs) : 0.0);
    j.kv("strategy_capacity_messages_per_s", procs > 0 ? double(st.msgs) / procs : 0.0); j.end_object();
    j.begin_object("latency");
    envinfo::write_hist(j, "e2e", st.e2e); envinfo::write_hist(j, "e2e_intended", st.e2e_intended); envinfo::write_hist(j, "queue", st.queue); envinfo::write_hist(j, "proc", st.proc);
    if (st.wire_age.count()) envinfo::write_hist(j, "wire_age", st.wire_age);
    j.end_object();
    j.begin_object("correctness");
    j.kv("reference_available", have_ref); j.kv("digest_expected", std::to_string(digest_expected)); j.kv("digest_actual", std::to_string(digest_actual));
    j.kv("digest_match", have_ref && digest_expected == digest_actual); j.kv("signal_checksum", std::int64_t(st.signal));
    j.kv("generated_packets", gen_packets); j.kv("generated_messages", gen_msgs); j.end_object();
}

static void print_summary(const Opts& o, const Stats& st, const ProdStats& ps, double elapsed_s, bool have_ref, bool match, int rx_cpu, int strat_cpu) {
    std::printf("pipeline: mode=%s queue=%s book=%s ring=%d rate=%s cpus rx=%d strat=%d\n", o.mode.c_str(), o.queue.c_str(), o.book.c_str(), o.ring, o.rate ? std::to_string(o.rate).c_str() : "max", rx_cpu, strat_cpu);
    std::printf("  %llu packets, %llu messages, %.1f MB in %.3f s  ->  %.2f M msgs/s, %.0f k packets/s\n", (unsigned long long)st.packets, (unsigned long long)st.msgs, double(st.bytes) / 1e6, elapsed_s,
                elapsed_s > 0 ? double(st.msgs) / elapsed_s / 1e6 : 0.0, elapsed_s > 0 ? double(st.packets) / elapsed_s / 1e3 : 0.0);
    std::printf("  lost(seq gaps)=%llu reordered=%llu parse_errors=%llu ring_full_stalls=%llu ring_full_drops=%llu\n", (unsigned long long)st.gaps, (unsigned long long)st.reordered, (unsigned long long)st.parse_errors, (unsigned long long)ps.full_stalls, (unsigned long long)ps.ring_full_drops);
    st.e2e.print("  e2e (rx -> book updated)"); st.queue.print("  queue wait in ring"); st.proc.print("  proc (parse+book+signal)");
    if (o.rate) st.e2e_intended.print("  e2e from INTENDED send time");
    if (st.wire_age.count()) st.wire_age.print("  wire age (sender ts -> rx)");
    if (have_ref) std::printf("  final book digest vs reference: %s\n", match ? "MATCH" : "MISMATCH");
}

template <class Queue, class Book>
static int run(const Opts& o, wl::Capture& cap, bool have_cap, u64 digest_expected, bool have_ref) {
    const double tpn = bench::ticks_per_ns(), ns_per_tick = 1.0 / tpn;
    int rx_cpu = o.rx_cpu, st_cpu = o.strat_cpu;
    if (o.no_pin) { rx_cpu = st_cpu = -1; } else { auto pr = affinity::default_core_pair(); if (rx_cpu == -2) rx_cpu = pr.first; if (st_cpu == -2) st_cpu = pr.second; }
    Queue q(std::size_t(o.ring));
    Book book(o.base, o.levels, o.max_orders);
    Stats st; ProdStats ps; std::atomic<bool> failed{false};
    st.samples.reserve(o.samples_max); st.samples.assign(o.samples_max, Sample{}); st.samples.clear();     // pre-touch: no page faults / allocation while measuring
    const u64 t_zero = now_ticks();
    const u64 start_ticks = t_zero + u64(30e6 * tpn);                                                       // replay pacing starts 30 ms from now
    std::thread strat([&] { strategy_thread<Queue, Book>(q, book, o, st, st_cpu, t_zero, ns_per_tick); });
    std::thread rx([&] { if (o.mode == "replay") replay_thread<Queue>(q, cap, o, ps, rx_cpu, start_ticks, ns_per_tick); else udp_thread<Queue>(q, o, ps, rx_cpu, failed); });
    rx.join(); strat.join();
    if (failed) return 1;
    const double elapsed = st.packets ? double(st.last_done - st.first_rx) * ns_per_tick * 1e-9 : 0.0;
    u64 digest_actual = ob::digest(book);
    bool match = have_ref && digest_actual == digest_expected;
    if (!o.quiet) print_summary(o, st, ps, elapsed, have_ref, match, rx_cpu, st_cpu);
    if (!o.out.empty()) { JsonWriter j; write_stats_json(j, o, st, ps, elapsed, digest_expected, digest_actual, have_ref, rx_cpu, st_cpu, ns_per_tick, have_cap ? cap.packets() : 0, have_cap ? cap.messages : 0);
        if (!j.write_file(o.out)) { std::fprintf(stderr, "cannot write %s\n", o.out.c_str()); return 1; } if (!o.quiet) std::printf("  wrote %s\n", o.out.c_str()); }
    if (!o.samples_csv.empty()) { FILE* f = std::fopen(o.samples_csv.c_str(), "w"); if (!f) { std::fprintf(stderr, "cannot write %s\n", o.samples_csv.c_str()); return 1; }
        std::fprintf(f, "idx,t_us,e2e_ns,e2e_intended_ns,seq\n"); for (std::size_t i = 0; i < st.samples.size(); ++i) std::fprintf(f, "%zu,%u,%u,%u,%u\n", i, st.samples[i].t_us, st.samples[i].e2e_ns, st.samples[i].e2e_int_ns, st.samples[i].seq); std::fclose(f); }
    if (!o.hist_csv.empty()) { FILE* f = std::fopen(o.hist_csv.c_str(), "w"); if (!f) return 1;
        std::fprintf(f, "series,lower_ns,upper_ns,count\n");
        st.e2e.for_each_bucket([&](u64 lo, u64 hi, u64 c) { std::fprintf(f, "e2e,%llu,%llu,%llu\n", (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)c); });
        st.e2e_intended.for_each_bucket([&](u64 lo, u64 hi, u64 c) { std::fprintf(f, "e2e_intended,%llu,%llu,%llu\n", (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)c); });
        st.proc.for_each_bucket([&](u64 lo, u64 hi, u64 c) { std::fprintf(f, "proc,%llu,%llu,%llu\n", (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)c); });
        std::fclose(f); }
    // exit code: non-zero when a reference exists and the final book is wrong (a pipeline that loses or reorders data must fail loudly)
    if (have_ref && !match && st.gaps == 0 && ps.ring_full_drops == 0) { std::fprintf(stderr, "ERROR: final book differs from the reference although no packet was lost\n"); return 3; }
    return 0;
}

template <class Queue> static int run_book(const Opts& o, wl::Capture& cap, bool hc, u64 de, bool hr) { return o.book == "v1" ? run<Queue, ob::BookV1>(o, cap, hc, de, hr) : run<Queue, ob::BookV2>(o, cap, hc, de, hr); }

int main(int argc, char** argv) {
    Opts o = parse_args(argc, argv);
    (void)bench::ticks_per_ns();                                                                              // calibrate the TSC once, before any thread starts
    if (o.rt) { sched_param sp{}; sp.sched_priority = 50; if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) std::fprintf(stderr, "warning: --rt: cannot set SCHED_FIFO (%s); continuing without\n", std::strerror(errno)); }
    wl::Capture cap; bool have_cap = false, have_ref = false; u64 digest_expected = 0;
    if (!o.capture.empty()) { std::string err; if (!wl::load_capture(o.capture, cap, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; } have_cap = true; }
    else if (o.mode == "replay") { wl::Config c; c.seed = o.seed; c.mid = o.base + std::int32_t(o.levels / 2); c.levels = o.levels; cap = wl::packetize(wl::generate(o.events, c)); have_cap = true; }
    if (have_cap) {                                                                                           // reference: the same packets through the simple book, sequentially
        ob::BookV1 ref(o.base, o.levels); ob::BookHandler<ob::BookV1> h(ref);
        for (std::size_t i = 0; i < cap.packets(); ++i) feed::parse(cap.packet(i), cap.len[i], h);
        digest_expected = ob::digest(ref); have_ref = true;
        if (o.mode == "replay" && !o.quiet) std::printf("source: %zu packets, %llu messages (%.1f MB); reference book built (%zu live orders)\n", cap.packets(), (unsigned long long)cap.messages, double(cap.data.size()) / 1e6, ref.order_count());
    }
    if (o.warmup * 10 > (have_cap ? cap.packets() : o.warmup * 10) && have_cap) o.warmup = cap.packets() / 10;
    if (!o.quiet) envinfo::print();
    if (o.queue == "spsc") return run_book<q::SpscRing<Slot>>(o, cap, have_cap, digest_expected, have_ref);
    if (o.queue == "mutex") return run_book<q::MutexRing<Slot>>(o, cap, have_cap, digest_expected, have_ref);
    return run_book<q::CvRing<Slot>>(o, cap, have_cap, digest_expected, have_ref);
}
