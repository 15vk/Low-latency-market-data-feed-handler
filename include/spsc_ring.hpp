// spsc_ring.hpp - single-producer / single-consumer queues with one common interface.
//
//   SpscRing<T,Order>  lock-free ring. Two monotonically increasing 64-bit counters (tail = written, head = read).
//                      * tail is written ONLY by the producer, head ONLY by the consumer
//                      * the producer publishes a slot with a RELEASE store of tail; the consumer reads tail with ACQUIRE
//                        (and symmetrically for head), so the slot's contents are visible before the index says it is ready
//                      * head, tail and each side's private cache live on separate 64-byte lines (no false sharing)
//                      * each side keeps a cached copy of the other side's counter and re-reads the shared one only when the
//                        cached value says "full"/"empty" -> most operations touch no shared cache line at all
//   MutexRing<T>       same storage, but a std::mutex protects the indices (baseline: what you get "by default")
//   CvRing<T>          MutexRing + condition variable; the consumer sleeps when empty (baseline: classic blocking queue)
//
// Interface (zero-copy, in place):  producer: claim() -> T* or nullptr(full); fill it; commit()
//                                   consumer: peek()  -> T* or nullptr(empty); use it; release()
//   plus push(const T&) / pop(T&) helpers, close()/closed() for shutdown.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <new>
#include <stdexcept>

namespace q {

constexpr std::size_t kLine = 64;

// Memory orders as a policy so the TEST can build a deliberately broken ring and prove ThreadSanitizer notices.
struct AcqRel  { static constexpr std::memory_order acquire = std::memory_order_acquire, release = std::memory_order_release; };
struct Relaxed { static constexpr std::memory_order acquire = std::memory_order_relaxed, release = std::memory_order_relaxed; };   // BROKEN on purpose

inline bool is_pow2(std::size_t n) { return n && !(n & (n - 1)); }

// Aligned array storage for slots (every slot starts on a cache line if T is a multiple of 64 bytes).
template <class T> class Slots {
public:
    explicit Slots(std::size_t n) : n_(n) {
        if (!is_pow2(n)) throw std::invalid_argument("capacity must be a power of two");
        std::size_t bytes = ((n * sizeof(T) + kLine - 1) / kLine) * kLine;
        p_ = static_cast<T*>(std::aligned_alloc(kLine, bytes)); if (!p_) throw std::bad_alloc();
        for (std::size_t i = 0; i < n; ++i) new (p_ + i) T();
    }
    ~Slots() { for (std::size_t i = 0; i < n_; ++i) p_[i].~T(); std::free(p_); }
    Slots(const Slots&) = delete; Slots& operator=(const Slots&) = delete;
    T& operator[](std::size_t i) { return p_[i]; }
private:
    std::size_t n_; T* p_ = nullptr;
};

// ---------------------------------------------------------------------------------------------------------- lock-free
template <class T, class Order = AcqRel>
class SpscRing {
public:
    static constexpr bool kBlocking = false;
    explicit SpscRing(std::size_t capacity) : cap_(capacity), mask_(capacity - 1), buf_(capacity) {}

    // ---- producer side
    T* claim() {
        std::uint64_t t = prod_.tail_local;
        if (t - prod_.head_cache == cap_) {                      // looks full: refresh our view of head (acquire: consumer finished reading that slot)
            prod_.head_cache = head_.v.load(Order::acquire);
            if (t - prod_.head_cache == cap_) return nullptr;
        }
        return &buf_[t & mask_];
    }
    void commit() { tail_.v.store(++prod_.tail_local, Order::release); }
    bool push(const T& x) { T* s = claim(); if (!s) return false; *s = x; commit(); return true; }

    // ---- consumer side
    T* peek() {
        std::uint64_t h = cons_.head_local;
        if (h == cons_.tail_cache) {                             // looks empty: refresh our view of tail (acquire: producer finished writing that slot)
            cons_.tail_cache = tail_.v.load(Order::acquire);
            if (h == cons_.tail_cache) return nullptr;
        }
        return &buf_[h & mask_];
    }
    void release() { head_.v.store(++cons_.head_local, Order::release); }
    bool pop(T& out) { T* s = peek(); if (!s) return false; out = *s; release(); return true; }

    void close() { closed_.v.store(true, std::memory_order_release); }
    bool closed() const { return closed_.v.load(std::memory_order_acquire); }
    std::size_t capacity() const { return cap_; }

private:
    struct alignas(kLine) Shared  { std::atomic<std::uint64_t> v{0}; };                      // one counter alone on its line
    struct alignas(kLine) Prod    { std::uint64_t tail_local = 0, head_cache = 0; };         // producer-private
    struct alignas(kLine) Cons    { std::uint64_t head_local = 0, tail_cache = 0; };         // consumer-private
    struct alignas(kLine) Flag    { std::atomic<bool> v{false}; };
    const std::size_t cap_, mask_;
    Slots<T> buf_;
    Shared tail_;       // written by producer, read by consumer
    Shared head_;       // written by consumer, read by producer
    Prod prod_;
    Cons cons_;
    Flag closed_;
};

// ---------------------------------------------------------------------------------------------------------- mutex baseline
template <class T>
class MutexRing {
public:
    static constexpr bool kBlocking = false;
    explicit MutexRing(std::size_t capacity) : cap_(capacity), mask_(capacity - 1), buf_(capacity) {}
    T* claim() { std::lock_guard<std::mutex> g(m_); return (tail_ - head_ == cap_) ? nullptr : &buf_[tail_ & mask_]; }
    void commit() { std::lock_guard<std::mutex> g(m_); ++tail_; }
    bool push(const T& x) { T* s = claim(); if (!s) return false; *s = x; commit(); return true; }
    T* peek() { std::lock_guard<std::mutex> g(m_); return (head_ == tail_) ? nullptr : &buf_[head_ & mask_]; }
    void release() { std::lock_guard<std::mutex> g(m_); ++head_; }
    bool pop(T& out) { T* s = peek(); if (!s) return false; out = *s; release(); return true; }
    void close() { closed_.store(true, std::memory_order_release); }
    bool closed() const { return closed_.load(std::memory_order_acquire); }
    std::size_t capacity() const { return cap_; }
private:
    const std::size_t cap_, mask_; Slots<T> buf_; std::mutex m_; std::uint64_t head_ = 0, tail_ = 0; std::atomic<bool> closed_{false};
};

// ---------------------------------------------------------------------------------------------------------- blocking baseline
// peek() SLEEPS until an item arrives (or the queue is closed and drained, then returns nullptr).
template <class T>
class CvRing {
public:
    static constexpr bool kBlocking = true;
    explicit CvRing(std::size_t capacity) : cap_(capacity), mask_(capacity - 1), buf_(capacity) {}
    T* claim() { std::lock_guard<std::mutex> g(m_); return (tail_ - head_ == cap_) ? nullptr : &buf_[tail_ & mask_]; }
    void commit() { { std::lock_guard<std::mutex> g(m_); ++tail_; } cv_.notify_one(); }
    bool push(const T& x) { T* s = claim(); if (!s) return false; *s = x; commit(); return true; }
    T* peek() { std::unique_lock<std::mutex> g(m_); cv_.wait(g, [&] { return head_ != tail_ || closed_; }); return (head_ == tail_) ? nullptr : &buf_[head_ & mask_]; }
    void release() { std::lock_guard<std::mutex> g(m_); ++head_; }
    bool pop(T& out) { T* s = peek(); if (!s) return false; out = *s; release(); return true; }
    void close() { { std::lock_guard<std::mutex> g(m_); closed_ = true; } cv_.notify_all(); }
    bool closed() const { return closed_; }
    std::size_t capacity() const { return cap_; }
private:
    const std::size_t cap_, mask_; Slots<T> buf_; std::mutex m_; std::condition_variable cv_; std::uint64_t head_ = 0, tail_ = 0; bool closed_ = false;
};

}  // namespace q
