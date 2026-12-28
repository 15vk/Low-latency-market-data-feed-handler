// mdtool.cpp - small helper used by the Python tests and the Makefile.
//   mdtool gen    --events N [--seed S] --out FILE      write a synthetic capture (same stream as tools/gen_feed.py)
//   mdtool digest FILE                                   parse a capture, apply it to BookV1 and BookV2, print counts and digests as JSON
#include <cstdio>
#include <cstring>
#include <string>

#include "feed.hpp"
#include "order_book.hpp"
#include "workload.hpp"

int main(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "gen") == 0) {
        std::uint64_t n = 100000, seed = 1; std::string out;
        for (int i = 2; i + 1 < argc; i += 2) { std::string a = argv[i]; if (a == "--events") n = std::stoull(argv[i + 1]); else if (a == "--seed") seed = std::stoull(argv[i + 1]); else if (a == "--out") out = argv[i + 1]; }
        if (out.empty()) { std::fprintf(stderr, "gen needs --out\n"); return 2; }
        wl::Config c; c.seed = seed; auto cap = wl::packetize(wl::generate(n, c));
        if (!wl::save_capture(cap, out)) { std::fprintf(stderr, "cannot write %s\n", out.c_str()); return 1; }
        std::printf("wrote %s: %zu packets, %llu messages\n", out.c_str(), cap.packets(), (unsigned long long)cap.messages); return 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "digest") == 0) {
        wl::Capture cap; std::string err; if (!wl::load_capture(argv[2], cap, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
        ob::BookV1 b1(ob::kDefaultBase, ob::kDefaultLevels); ob::BookV2 b2(ob::kDefaultBase, ob::kDefaultLevels, 1u << 20);
        ob::BookHandler<ob::BookV1> h1(b1); ob::BookHandler<ob::BookV2> h2(b2); std::uint64_t msgs = 0, bad = 0;
        for (std::size_t i = 0; i < cap.packets(); ++i) { auto r = feed::parse(cap.packet(i), cap.len[i], h1); feed::parse(cap.packet(i), cap.len[i], h2); msgs += r.msgs; bad += r.status != feed::Status::Ok; }
        std::printf("{\"packets\":%zu,\"messages\":%llu,\"parse_errors\":%llu,\"rejected\":%llu,\"orders\":%zu,\"digest_v1\":\"%llu\",\"digest_v2\":\"%llu\"}\n", cap.packets(), (unsigned long long)msgs, (unsigned long long)bad,
                    (unsigned long long)h1.rejected(), b1.order_count(), (unsigned long long)ob::digest(b1), (unsigned long long)ob::digest(b2));
        return 0;
    }
    std::fprintf(stderr, "usage: mdtool gen --events N [--seed S] --out FILE | mdtool digest FILE\n"); return 2;
}
