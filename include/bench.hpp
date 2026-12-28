// bench.hpp - the timing harness for the whole project (Week 1, Topic 5).
// Header only. No heap allocation after construction. Linux x86-64, GCC/Clang.
//   - tsc_begin()/tsc_end(): serialized cycle counter reads (a few ns, vs ~23 ns for steady_clock::now())
//   - ticks_per_ns():        TSC frequency, calibrated once against steady_clock
//   - Histogram:             fixed-size, log-linear buckets, O(1) record(), p50/p99/p99.9 with <= 3.2% error
//   - do_not_optimize():     stops the compiler from deleting the work you want to time
#pragma once
#include <x86intrin.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace bench {

// ------------------------------------------------------------------ compiler barriers
template <class T> inline void do_not_optimize(const T& v) { asm volatile("" : : "r,m"(v) : "memory"); }
inline void clobber_memory() { asm volatile("" : : : "memory"); }

// ------------------------------------------------------------------ cycle counter
// Start: lfence stops EARLIER instructions from sliding past the read; the second lfence stops LATER ones from starting early.
inline std::uint64_t tsc_begin() { _mm_lfence(); std::uint64_t t = __rdtsc(); _mm_lfence(); return t; }
// End: rdtscp waits for earlier instructions to finish; the lfence keeps later ones from starting before the read.
inline std::uint64_t tsc_end() { unsigned aux; std::uint64_t t = __rdtscp(&aux); _mm_lfence(); return t; }

inline double calibrate_ticks_per_ns() {                 // median of 3 windows of 40 ms
    using clk = std::chrono::steady_clock; double r[3];
    for (double& x : r) {
        auto c0 = clk::now(); std::uint64_t t0 = __rdtsc();
        while (clk::now() - c0 < std::chrono::milliseconds(40)) {}
        auto c1 = clk::now(); std::uint64_t t1 = __rdtsc();
        x = double(t1 - t0) / double(std::chrono::duration_cast<std::chrono::nanoseconds>(c1 - c0).count());
    }
    std::sort(r, r + 3); return r[1];
}
inline double ticks_per_ns() { static const double v = calibrate_ticks_per_ns(); return v; }   // computed once, thread-safe
inline std::uint64_t ticks_to_ns(std::uint64_t t) { return std::uint64_t(double(t) / ticks_per_ns() + 0.5); }

// ------------------------------------------------------------------ histogram
// Values 0..31 get an exact bucket each. Above that, every power of two is split into 32 equal sub-buckets,
// so a bucket is never wider than 1/32 (3.1%) of the values in it. 36 groups x 32 = 1152 buckets = 9 KB (fits in L1).
class Histogram {
public:
    static constexpr int SUB_BITS = 5, MAX_BITS = 40;                       // values up to 2^40 ns (~18 min)
    static constexpr std::size_t SUB = std::size_t(1) << SUB_BITS;
    static constexpr std::size_t BUCKETS = std::size_t(MAX_BITS - SUB_BITS + 1) * SUB;

    static std::size_t index(std::uint64_t v) {
        if (v >= (std::uint64_t(1) << MAX_BITS)) v = (std::uint64_t(1) << MAX_BITS) - 1;     // clamp huge values into the last bucket
        if (v < SUB) return std::size_t(v);
        int msb = 63 - __builtin_clzll(v), shift = msb - SUB_BITS;
        return std::size_t(shift + 1) * SUB + std::size_t((v >> shift) - SUB);
    }
    static std::uint64_t lower(std::size_t i) {                             // smallest value that maps to bucket i
        if (i < SUB) return i;
        std::size_t shift = i / SUB - 1, sub = i % SUB;
        return (std::uint64_t(SUB + sub)) << shift;
    }
    static std::uint64_t upper(std::size_t i) {                             // largest value that maps to bucket i
        if (i < SUB) return i;
        std::size_t shift = i / SUB - 1;
        return lower(i) + (std::uint64_t(1) << shift) - 1;
    }

    void record(std::uint64_t v) {
        ++c_[index(v)]; ++total_; sum_ += v;
        if (v < min_) min_ = v;
        if (v > max_) max_ = v;
    }
    void merge(const Histogram& o) {
        for (std::size_t i = 0; i < BUCKETS; ++i) c_[i] += o.c_[i];
        total_ += o.total_; sum_ += o.sum_; min_ = std::min(min_, o.min_); max_ = std::max(max_, o.max_);
    }
    void reset() { *this = Histogram{}; }

    std::uint64_t count() const { return total_; }
    std::uint64_t min() const { return total_ ? min_ : 0; }
    std::uint64_t max() const { return max_; }
    double mean() const { return total_ ? double(sum_) / double(total_) : 0.0; }

    // Smallest bucket upper edge that covers at least p% of samples (p in [0,100]). Never below the true value, at most 3.1% above it.
    std::uint64_t percentile(double p) const {
        if (!total_) return 0;
        if (p <= 0) return min_;
        std::uint64_t target = std::uint64_t(p / 100.0 * double(total_) + 0.999999999);
        if (target < 1) target = 1;
        if (target > total_) target = total_;
        std::uint64_t cum = 0;
        for (std::size_t i = 0; i < BUCKETS; ++i) { cum += c_[i]; if (cum >= target) return std::min(upper(i), max_); }
        return max_;
    }
    // Visit every non-empty bucket: f(lower_ns, upper_ns, count). Used to export a CDF/histogram to CSV.
    template <class F> void for_each_bucket(F f) const { for (std::size_t i = 0; i < BUCKETS; ++i) if (c_[i]) f(lower(i), upper(i), c_[i]); }
    void print(const char* label, const char* unit = "ns") const {
        std::printf("%-34s n=%-9llu min %llu | p50 %llu | p90 %llu | p99 %llu | p99.9 %llu | p99.99 %llu | max %llu | mean %.1f (%s)\n", label,
                    (unsigned long long)count(), (unsigned long long)min(), (unsigned long long)percentile(50), (unsigned long long)percentile(90),
                    (unsigned long long)percentile(99), (unsigned long long)percentile(99.9), (unsigned long long)percentile(99.99),
                    (unsigned long long)max(), mean(), unit);
    }
private:
    std::array<std::uint64_t, BUCKETS> c_{};
    std::uint64_t total_ = 0, sum_ = 0, min_ = ~std::uint64_t(0), max_ = 0;
};

// ------------------------------------------------------------------ RAII region timer (Topic 1 again)
class ScopedTicks {
    Histogram& h_; std::uint64_t t0_;
public:
    explicit ScopedTicks(Histogram& h) : h_(h), t0_(tsc_begin()) {}
    ~ScopedTicks() { h_.record(ticks_to_ns(tsc_end() - t0_)); }
    ScopedTicks(const ScopedTicks&) = delete; ScopedTicks& operator=(const ScopedTicks&) = delete;
};

}  // namespace bench
