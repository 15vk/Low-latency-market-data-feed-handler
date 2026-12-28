// affinity.hpp - pin threads to CPU cores and pick two CPUs on DIFFERENT physical cores.
#pragma once
#include <pthread.h>
#include <sched.h>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace affinity {

inline bool pin_this_thread(int cpu) {
    if (cpu < 0) return false;
    cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof set, &set) == 0;
}
inline std::vector<int> allowed_cpus() {                       // CPUs this process may run on
    std::vector<int> v; cpu_set_t set; CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof set, &set) == 0) for (int c = 0; c < CPU_SETSIZE; ++c) if (CPU_ISSET(c, &set)) v.push_back(c);
    return v;
}
inline std::set<int> parse_cpu_list(const std::string& s) {     // "0-1,4" -> {0,1,4}
    std::set<int> out; std::stringstream ss(s); std::string part;
    while (std::getline(ss, part, ',')) {
        if (part.empty()) continue;
        auto dash = part.find('-');
        if (dash == std::string::npos) out.insert(std::stoi(part));
        else for (int c = std::stoi(part.substr(0, dash)); c <= std::stoi(part.substr(dash + 1)); ++c) out.insert(c);
    }
    return out;
}
inline std::set<int> siblings_of(int cpu) {                    // hyper-thread siblings (includes cpu itself); falls back to {cpu}
    std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/topology/thread_siblings_list");
    std::string line; if (f && std::getline(f, line)) { try { auto s = parse_cpu_list(line); if (!s.empty()) return s; } catch (...) {} }
    return {cpu};
}
// Two CPUs that do not share a physical core (so the hand-off is core-to-core, not hyper-thread-to-hyper-thread).
inline std::pair<int, int> default_core_pair() {
    auto cpus = allowed_cpus(); if (cpus.empty()) return {0, 1};
    int a = cpus[0]; auto sib = siblings_of(a);
    for (int c : cpus) if (!sib.count(c)) return {a, c};
    return {a, cpus.size() > 1 ? cpus[1] : a};
}

}  // namespace affinity
