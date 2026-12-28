// workload.hpp - deterministic synthetic market-data workload, packetizer and capture-file I/O.
// Used by the tests, the benchmarks, the pipeline (replay mode) and the cross-language check.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "feed.hpp"
#include "order_book.hpp"

namespace wl {

struct SplitMix64 {                                             // tiny, fast, good enough, and trivially portable to Python
    std::uint64_t s;
    explicit SplitMix64(std::uint64_t seed) : s(seed) {}
    std::uint64_t next() { std::uint64_t z = (s += 0x9E3779B97F4A7C15ULL); z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL; z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL; return z ^ (z >> 31); }
    std::uint32_t below(std::uint32_t n) { return std::uint32_t((next() >> 32) * n >> 32); }          // [0, n)
    double uniform() { return double(next() >> 11) * (1.0 / 9007199254740992.0); }                    // [0, 1)
};
inline std::uint64_t mix64(std::uint64_t z) { z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL; z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL; return z ^ (z >> 31); }   // bijective

struct Event { std::uint8_t type; feed::Side side; std::uint32_t qty; std::int32_t price; std::uint64_t id; };   // 24 B; type = feed::kType*

struct Config {
    std::uint64_t seed = 1;
    std::int32_t  mid = ob::kDefaultMid;
    std::uint32_t levels = ob::kDefaultLevels;
    std::uint32_t target_live = 20000;                           // steady-state number of resting orders
    double p_add_below = 0.55, p_add_above = 0.35;               // chance that the next event is an add (below / above target_live)
    double p_cancel_of_rest = 0.6;                               // of the non-add events, the share that are cancels (rest = modifies)
    double tick_decay = 0.12;                                    // distance from mid ~ geometric: most orders sit near the top of book
};

// Generates n events. Ids are random-looking but distinct (bijective mix of a counter). Never produces an invalid event
// (modify/cancel always target a live order), so rejected==0 on a correct book.
inline std::vector<Event> generate(std::size_t n, const Config& c = {}) {
    SplitMix64 rng(c.seed); std::vector<Event> ev; ev.reserve(n);
    std::vector<std::uint64_t> live; live.reserve(c.target_live * 2);
    std::uint64_t counter = 0; const int maxd = int(c.levels / 2) - 2;
    for (std::size_t i = 0; i < n; ++i) {
        double pa = live.size() < c.target_live ? c.p_add_below : c.p_add_above;
        if (live.empty() || rng.uniform() < pa) {
            int d = 1; while (d < maxd && rng.uniform() > c.tick_decay) ++d;            // geometric
            bool buy = rng.next() & 1;
            std::int32_t price = buy ? c.mid - d : c.mid + d;
            std::uint64_t id = mix64(++counter + (c.seed << 40));
            ev.push_back({feed::kTypeAdd, buy ? feed::Side::Buy : feed::Side::Sell, 1 + rng.below(500), price, id});
            live.push_back(id);
        } else {
            std::size_t k = rng.below(std::uint32_t(live.size()));
            std::uint64_t id = live[k];
            if (rng.uniform() < c.p_cancel_of_rest) { ev.push_back({feed::kTypeCancel, feed::Side::Buy, 0, 0, id}); live[k] = live.back(); live.pop_back(); }
            else ev.push_back({feed::kTypeModify, feed::Side::Buy, 1 + rng.below(500), 0, id});
        }
    }
    return ev;
}

template <class Book> inline ob::Result apply(Book& b, const Event& e) {
    switch (e.type) { case feed::kTypeAdd: return b.add(e.side, e.price, e.qty, e.id); case feed::kTypeModify: return b.modify(e.id, e.qty); default: return b.cancel(e.id); }
}

// ---------------------------------------------------------------------------------------------- packets
struct Capture {                                                 // many packets in one contiguous blob
    std::vector<std::uint8_t> data; std::vector<std::uint32_t> off; std::vector<std::uint16_t> len;
    std::size_t packets() const { return off.size(); }
    const std::uint8_t* packet(std::size_t i) const { return data.data() + off[i]; }
    std::uint64_t messages = 0;
};

inline Capture packetize(const std::vector<Event>& ev, unsigned max_msgs_per_packet = 12, std::uint64_t ts0_ns = 0, std::uint64_t ts_step_ns = 1000) {
    Capture c; c.data.reserve(ev.size() * 24); std::uint8_t buf[feed::kMaxPacket]; std::uint32_t seq = 1; std::size_t i = 0;
    while (i < ev.size()) {
        feed::PacketBuilder pb(buf, sizeof buf, seq, ts0_ns + std::uint64_t(seq - 1) * ts_step_ns);
        while (i < ev.size() && pb.count() < max_msgs_per_packet) {
            const Event& e = ev[i]; bool ok = e.type == feed::kTypeAdd ? pb.add(e.side, e.price, e.qty, e.id) : e.type == feed::kTypeModify ? pb.modify(e.id, e.qty) : pb.cancel(e.id);
            if (!ok) break;
            ++i; ++c.messages;
        }
        std::size_t n = pb.finish();
        c.off.push_back(std::uint32_t(c.data.size())); c.len.push_back(std::uint16_t(n)); c.data.insert(c.data.end(), buf, buf + n); ++seq;
    }
    return c;
}

// ---------------------------------------------------------------------------------------------- capture file: "MDF1" then repeated [u16 len][packet]
inline bool save_capture(const Capture& c, const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "wb"); if (!f) return false;
    std::fwrite("MDF1", 1, 4, f);
    for (std::size_t i = 0; i < c.packets(); ++i) { std::uint16_t l = c.len[i]; std::fwrite(&l, 2, 1, f); std::fwrite(c.packet(i), 1, l, f); }
    return std::fclose(f) == 0;
}
// Returns false (and sets err) on a bad file. Counts messages by walking each packet header only.
inline bool load_capture(const std::string& path, Capture& c, std::string& err) {
    FILE* f = std::fopen(path.c_str(), "rb"); if (!f) { err = "cannot open " + path; return false; }
    char magic[4];
    if (std::fread(magic, 1, 4, f) != 4 || std::memcmp(magic, "MDF1", 4) != 0) { std::fclose(f); err = "not an MDF1 capture: " + path; return false; }
    c = Capture{};
    for (;;) {
        std::uint16_t l; if (std::fread(&l, 2, 1, f) != 1) break;
        if (l < feed::kHeaderSize || l > feed::kMaxPacket) { std::fclose(f); err = "bad packet length in capture"; return false; }
        std::size_t at = c.data.size(); c.data.resize(at + l);
        if (std::fread(c.data.data() + at, 1, l, f) != l) { std::fclose(f); err = "truncated capture"; return false; }
        c.off.push_back(std::uint32_t(at)); c.len.push_back(l); c.messages += c.data[at + 3];
    }
    std::fclose(f); return true;
}

}  // namespace wl
