// envinfo.hpp - record WHERE a number was measured (CPU, kernel, compiler, VM or not). Numbers without this are not reproducible.
#pragma once
#include <sys/utsname.h>
#include <unistd.h>
#include <fstream>
#include <string>
#include "bench.hpp"
#include "json_out.hpp"

#ifndef BUILD_FLAGS
#define BUILD_FLAGS "unknown"
#endif

namespace envinfo {
inline std::string cpu_model() {
    std::ifstream f("/proc/cpuinfo"); std::string line;
    while (std::getline(f, line)) if (line.rfind("model name", 0) == 0) { auto c = line.find(':'); if (c != std::string::npos) return line.substr(c + 2); }
    return "unknown";
}
inline bool hypervisor() {                                       // the "hypervisor" CPU flag is set inside a VM
    std::ifstream f("/proc/cpuinfo"); std::string line;
    while (std::getline(f, line)) if (line.rfind("flags", 0) == 0) return line.find(" hypervisor") != std::string::npos;
    return false;
}
inline int online_cpus() { long n = sysconf(_SC_NPROCESSORS_ONLN); return n > 0 ? int(n) : 0; }
inline void write(JsonWriter& j) {
    utsname u{}; uname(&u);
    j.begin_object("env");
    j.kv("cpu", cpu_model()); j.kv("online_cpus", online_cpus()); j.kv("virtual_machine", hypervisor());
    j.kv("kernel", std::string(u.release)); j.kv("compiler", std::string(__VERSION__)); j.kv("flags", std::string(BUILD_FLAGS));
    j.kv("tsc_ghz", bench::ticks_per_ns());
    j.end_object();
}
inline void write_hist(JsonWriter& j, const char* key, const bench::Histogram& h) {
    j.begin_object(key); j.kv("samples", h.count()); j.kv("min_ns", h.min()); j.kv("p50_ns", h.percentile(50)); j.kv("p90_ns", h.percentile(90)); j.kv("p99_ns", h.percentile(99));
    j.kv("p99_9_ns", h.percentile(99.9)); j.kv("p99_99_ns", h.percentile(99.99)); j.kv("max_ns", h.max()); j.kv("mean_ns", h.mean()); j.end_object();
}
inline void print() {
    std::printf("env: %s | %d cpus | %s | tsc %.3f GHz | %s\n", cpu_model().c_str(), online_cpus(), hypervisor() ? "VM" : "bare metal", bench::ticks_per_ns(), __VERSION__);
}
}  // namespace envinfo
