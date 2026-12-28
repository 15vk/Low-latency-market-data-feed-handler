// order_book.hpp - two order books with the same interface (market-by-price view + per-order table).
//
//   BookV1  Reference. std::map (price -> level) + std::unordered_map (id -> order). Simple and obviously correct,
//           but allocates on every new price level / new order and chases pointers. It is the oracle for the tests
//           and the baseline for the benchmark.
//   BookV2  The hot-path book. Nothing is allocated after the constructor.
//             * price ladder: a flat array of Level{qty,count}, one slot per tick of a fixed window [base, base+levels)
//             * best bid / best ask: a 2-level bitmap (64 x 64 bits = 4096 ticks) searched with clz/ctz, O(1)
//             * order table: open-addressing hash (linear probing, backward-shift delete) in one flat array
//
// Semantics (identical in V1 and V2, checked by a randomized differential test):
//   add(side,price,qty,id)  rejects: qty==0 (BadQty), price outside the window (OutOfRange), id already live (Duplicate), table full (Full)
//   modify(id,new_qty)      sets the order's quantity; new_qty==0 behaves like cancel; unknown id -> Unknown
//   cancel(id)              removes the order; unknown id -> Unknown
// The book never "matches": it mirrors the exchange's book from the feed, so bid >= ask is not an error here.
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <new>
#include <unordered_map>
#include <vector>

#include "feed.hpp"

namespace ob {

using Side = feed::Side;
enum class Result : std::uint8_t { Ok = 0, Duplicate, Unknown, OutOfRange, Full, BadQty, kCount };
constexpr std::size_t kResultCount = std::size_t(Result::kCount);

constexpr std::int32_t kDefaultMid    = 100000;                 // ticks
constexpr std::uint32_t kDefaultLevels = 4096;                  // price window, max for BookV2
constexpr std::int32_t kDefaultBase   = kDefaultMid - std::int32_t(kDefaultLevels / 2);

struct Best { bool valid = false; std::int32_t price = 0; std::uint64_t qty = 0; };

// ====================================================================================================== V1 (reference)
class BookV1 {
public:
    struct Level { std::uint64_t qty = 0; std::uint32_t count = 0; };
    explicit BookV1(std::int32_t base = kDefaultBase, std::uint32_t levels = kDefaultLevels, std::size_t = 0) : base_(base), levels_(levels) {}

    Result add(Side s, std::int32_t price, std::uint32_t qty, std::uint64_t id) {
        if (qty == 0) return Result::BadQty;
        if (!in_range(price)) return Result::OutOfRange;
        if (orders_.count(id)) return Result::Duplicate;
        orders_.emplace(id, Order{price, qty, s});
        Level& l = side_map(s)[price]; l.qty += qty; ++l.count;
        return Result::Ok;
    }
    Result modify(std::uint64_t id, std::uint32_t new_qty) {
        auto it = orders_.find(id); if (it == orders_.end()) return Result::Unknown;
        if (new_qty == 0) return cancel(id);
        Level& l = side_map(it->second.side)[it->second.price];
        l.qty = l.qty - it->second.qty + new_qty; it->second.qty = new_qty;
        return Result::Ok;
    }
    Result cancel(std::uint64_t id) {
        auto it = orders_.find(id); if (it == orders_.end()) return Result::Unknown;
        auto& m = side_map(it->second.side); auto lv = m.find(it->second.price);
        lv->second.qty -= it->second.qty;
        if (--lv->second.count == 0) m.erase(lv);
        orders_.erase(it);
        return Result::Ok;
    }
    Best best_bid() const { if (bids_.empty()) return {}; auto it = bids_.rbegin(); return {true, it->first, it->second.qty}; }
    Best best_ask() const { if (asks_.empty()) return {}; auto it = asks_.begin();  return {true, it->first, it->second.qty}; }
    std::size_t order_count() const { return orders_.size(); }
    // visit levels of one side in ascending price order: f(price, qty, count)
    template <class F> void for_each_level(Side s, F f) const { for (auto& kv : side_map(s)) f(kv.first, kv.second.qty, kv.second.count); }
    bool in_range(std::int32_t p) const { return std::int64_t(p) - base_ >= 0 && std::int64_t(p) - base_ < levels_; }
private:
    struct Order { std::int32_t price; std::uint32_t qty; Side side; };
    std::map<std::int32_t, Level>&       side_map(Side s)       { return s == Side::Buy ? bids_ : asks_; }
    const std::map<std::int32_t, Level>& side_map(Side s) const { return s == Side::Buy ? bids_ : asks_; }
    std::int32_t base_; std::uint32_t levels_;
    std::map<std::int32_t, Level> bids_, asks_;
    std::unordered_map<std::uint64_t, Order> orders_;
};

// ====================================================================================================== V2 (hot path)
class BookV2 {
public:
    static constexpr std::uint32_t kMaxLevels = 4096;           // 64 words x 64 bits
    struct Level { std::uint64_t qty; std::uint32_t count; std::uint32_t pad; };     // 16 B -> 4 levels per cache line

    // max_orders: capacity of the live-order table (the hash table gets >= 2x slots, so load factor <= 0.5).
    explicit BookV2(std::int32_t base = kDefaultBase, std::uint32_t levels = kDefaultLevels, std::size_t max_orders = 1u << 17)
        : base_(base), levels_(levels > kMaxLevels ? kMaxLevels : levels), max_orders_(max_orders) {
        std::size_t slots = 16; while (slots < 2 * max_orders) slots <<= 1;
        mask_ = slots - 1;
        shift_ = 64 - unsigned(__builtin_ctzll(slots));
        table_ = static_cast<Entry*>(std::aligned_alloc(64, slots * sizeof(Entry)));   // slots*16 is a multiple of 64
        if (!table_) throw std::bad_alloc();
        std::memset(table_, 0, slots * sizeof(Entry));
        for (auto& v : lv_) { v = static_cast<Level*>(std::aligned_alloc(64, kMaxLevels * sizeof(Level))); if (!v) throw std::bad_alloc(); std::memset(v, 0, kMaxLevels * sizeof(Level)); }
        for (auto& w : words_) w.fill(0);
        summary_.fill(0);
    }
    ~BookV2() { std::free(table_); for (auto v : lv_) std::free(v); }
    BookV2(const BookV2&) = delete; BookV2& operator=(const BookV2&) = delete;

    Result add(Side s, std::int32_t price, std::uint32_t qty, std::uint64_t id) {
        if (qty == 0) return Result::BadQty;
        std::int64_t idx = std::int64_t(price) - base_;
        if (idx < 0 || idx >= std::int64_t(levels_)) return Result::OutOfRange;
        if (size_ >= max_orders_) return Result::Full;
        std::size_t i = home(id);
        while (table_[i].used) { if (table_[i].id == id) return Result::Duplicate; i = (i + 1) & mask_; }
        table_[i] = Entry{id, qty, std::uint16_t(idx), std::uint8_t(s), 1};
        ++size_;
        Level& l = lv_[unsigned(s)][idx]; l.qty += qty;
        if (l.count++ == 0) set_bit(unsigned(s), unsigned(idx));
        return Result::Ok;
    }
    Result modify(std::uint64_t id, std::uint32_t new_qty) {
        std::size_t i = find(id); if (i == kNone) return Result::Unknown;
        if (new_qty == 0) return cancel(id);
        Entry& e = table_[i];
        Level& l = lv_[e.side][e.idx]; l.qty = l.qty - e.qty + new_qty; e.qty = new_qty;
        return Result::Ok;
    }
    Result cancel(std::uint64_t id) {
        std::size_t i = find(id); if (i == kNone) return Result::Unknown;
        Entry e = table_[i];
        Level& l = lv_[e.side][e.idx]; l.qty -= e.qty;
        if (--l.count == 0) clear_bit(e.side, e.idx);
        erase_at(i); --size_;
        return Result::Ok;
    }
    Best best_bid() const {                                     // highest set bit
        std::uint64_t sm = summary_[0]; if (!sm) return {};
        unsigned w = 63u - unsigned(__builtin_clzll(sm)); unsigned b = 63u - unsigned(__builtin_clzll(words_[0][w]));
        unsigned idx = w * 64 + b; return {true, base_ + std::int32_t(idx), lv_[0][idx].qty};
    }
    Best best_ask() const {                                     // lowest set bit
        std::uint64_t sm = summary_[1]; if (!sm) return {};
        unsigned w = unsigned(__builtin_ctzll(sm)); unsigned b = unsigned(__builtin_ctzll(words_[1][w]));
        unsigned idx = w * 64 + b; return {true, base_ + std::int32_t(idx), lv_[1][idx].qty};
    }
    std::size_t order_count() const { return size_; }
    std::size_t table_bytes() const { return (mask_ + 1) * sizeof(Entry) + 2 * kMaxLevels * sizeof(Level); }
    template <class F> void for_each_level(Side s, F f) const {
        unsigned sd = unsigned(s);
        for (unsigned w = 0; w < 64; ++w) { std::uint64_t bits = words_[sd][w];
            while (bits) { unsigned b = unsigned(__builtin_ctzll(bits)); bits &= bits - 1; unsigned idx = w * 64 + b;
                f(base_ + std::int32_t(idx), lv_[sd][idx].qty, lv_[sd][idx].count); } }
    }
    bool in_range(std::int32_t p) const { return std::int64_t(p) - base_ >= 0 && std::int64_t(p) - base_ < levels_; }
private:
    struct Entry { std::uint64_t id; std::uint32_t qty; std::uint16_t idx; std::uint8_t side; std::uint8_t used; };   // 16 B
    static_assert(sizeof(Entry) == 16);
    static constexpr std::size_t kNone = ~std::size_t(0);
    std::size_t home(std::uint64_t id) const { return std::size_t((id * 0x9E3779B97F4A7C15ULL) >> shift_); }   // Fibonacci hashing
    std::size_t find(std::uint64_t id) const {
        std::size_t i = home(id);
        while (table_[i].used) { if (table_[i].id == id) return i; i = (i + 1) & mask_; }
        return kNone;
    }
    // Backward-shift deletion: no tombstones, so probe chains never grow with churn.
    void erase_at(std::size_t i) {
        std::size_t j = i;
        for (;;) {
            j = (j + 1) & mask_;
            if (!table_[j].used) break;
            std::size_t k = home(table_[j].id);                 // where entry j would like to live
            bool movable = (j > i) ? (k <= i || k > j) : (k <= i && k > j);
            if (movable) { table_[i] = table_[j]; i = j; }
        }
        table_[i].used = 0;
    }
    void set_bit(unsigned s, unsigned idx)   { words_[s][idx >> 6] |= std::uint64_t(1) << (idx & 63); summary_[s] |= std::uint64_t(1) << (idx >> 6); }
    void clear_bit(unsigned s, unsigned idx) { if ((words_[s][idx >> 6] &= ~(std::uint64_t(1) << (idx & 63))) == 0) summary_[s] &= ~(std::uint64_t(1) << (idx >> 6)); }

    std::int32_t base_; std::uint32_t levels_; std::size_t max_orders_, size_ = 0, mask_ = 0; unsigned shift_ = 0;
    Entry* table_ = nullptr;
    Level* lv_[2] = {nullptr, nullptr};
    std::array<std::array<std::uint64_t, 64>, 2> words_{};
    std::array<std::uint64_t, 2> summary_{};
};

// ====================================================================================================== glue
// Counts the outcome of every operation. Plugs straight into feed::parse<H>().
template <class Book>
struct BookHandler {
    Book& book;
    std::array<std::uint64_t, kResultCount> add_res{}, mod_res{}, can_res{};
    explicit BookHandler(Book& b) : book(b) {}
    void on_add(feed::AddView v)       { ++add_res[std::size_t(book.add(v.side(), v.price(), v.qty(), v.order_id()))]; }
    void on_modify(feed::ModifyView v) { ++mod_res[std::size_t(book.modify(v.order_id(), v.new_qty()))]; }
    void on_cancel(feed::CancelView v) { ++can_res[std::size_t(book.cancel(v.order_id()))]; }
    std::uint64_t rejected() const { std::uint64_t r = 0; for (std::size_t i = 1; i < kResultCount; ++i) r += add_res[i] + mod_res[i] + can_res[i]; return r; }
};

// FNV-1a over the whole book state (levels in ascending price order, both sides, then the order count).
// Python (tools/mdlib.py) computes the same value from an independent book, so the three implementations can be compared.
template <class Book>
std::uint64_t digest(const Book& b) {
    std::uint64_t h = 1469598103934665603ULL;
    auto mix = [&](std::uint64_t x) { h ^= x; h *= 1099511628211ULL; };
    for (Side s : {Side::Buy, Side::Sell}) {
        b.for_each_level(s, [&](std::int32_t price, std::uint64_t qty, std::uint32_t count) { mix(std::uint32_t(price)); mix(qty); mix(count); });
        mix(~std::uint64_t(0));
    }
    mix(b.order_count());
    return h;
}

}  // namespace ob
