// feed.hpp - binary market-data feed: wire format, zero-copy parser, packet builder.
// Header only, no heap allocation, no exceptions. Little-endian on the wire (same as x86: no byte swapping).
//
// PACKET  (one UDP datagram, at most 1472 bytes)
//   offset size  field
//   0      2     magic     = 0x4D44
//   2      1     version   = 1
//   3      1     count     number of messages that follow (0..255)
//   4      4     seq       packet sequence number (gap = lost packet)
//   8      8     ts_ns     sender timestamp, nanoseconds
//   16     ...   count messages, back to back
//
// MESSAGE  (every message starts with [type u8][len u8]; len = total bytes of that message, so unknown types can be skipped)
//   ADD    type 1, len 24:  [2] side u8 (0 buy, 1 sell) | [4] price i32 (ticks) | [8] order_id u64 | [16] qty u32 | pad
//   MODIFY type 2, len 16:  [4] new_qty u32 | [8] order_id u64
//   CANCEL type 3, len 16:  [8] order_id u64
// Every message length is a multiple of 8, so each message starts 8-byte aligned if the packet buffer does.
#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace feed {

static_assert(std::endian::native == std::endian::little, "wire format is little-endian");

constexpr std::uint16_t kMagic = 0x4D44;
constexpr std::uint8_t  kVersion = 1;
constexpr std::size_t   kHeaderSize = 16, kAddSize = 24, kModifySize = 16, kCancelSize = 16, kMaxPacket = 1472;
enum : std::uint8_t { kTypeAdd = 1, kTypeModify = 2, kTypeCancel = 3 };
enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

// memcpy loads: legal for any alignment, and the compiler turns each into ONE mov instruction.
template <class T> inline T load(const std::uint8_t* p) { T v; std::memcpy(&v, p, sizeof v); return v; }
template <class T> inline void store(std::uint8_t* p, T v) { std::memcpy(p, &v, sizeof v); }

// ------------------------------------------------------------------ views: pointers INTO the receive buffer, no copying
struct AddView    { const std::uint8_t* p;
    Side side() const { return Side(p[2]); } std::int32_t price() const { return load<std::int32_t>(p + 4); }
    std::uint64_t order_id() const { return load<std::uint64_t>(p + 8); } std::uint32_t qty() const { return load<std::uint32_t>(p + 16); } };
struct ModifyView { const std::uint8_t* p;
    std::uint32_t new_qty() const { return load<std::uint32_t>(p + 4); } std::uint64_t order_id() const { return load<std::uint64_t>(p + 8); } };
struct CancelView { const std::uint8_t* p;
    std::uint64_t order_id() const { return load<std::uint64_t>(p + 8); } };

// ------------------------------------------------------------------ parser
enum class Status : std::uint8_t { Ok, TooShort, BadMagic, BadVersion, BadLength, Truncated, TrailingBytes };
struct ParseResult {
    Status status = Status::Ok;
    std::uint8_t msgs = 0;          // messages walked (including skipped unknown ones)
    std::uint8_t unknown = 0;       // unknown types skipped
    std::uint32_t seq = 0;
    std::uint64_t ts_ns = 0;
    std::size_t consumed = 0;       // bytes accepted
};

// H must provide on_add(AddView), on_modify(ModifyView), on_cancel(CancelView). H is a template parameter (Topic 3),
// so the calls are inlined into the loop. Messages that come BEFORE a fault are delivered; status tells you about the fault.
template <class H>
inline ParseResult parse(const std::uint8_t* buf, std::size_t n, H& h) {
    ParseResult r;
    if (n < kHeaderSize)                          { r.status = Status::TooShort;   return r; }
    if (load<std::uint16_t>(buf) != kMagic)       { r.status = Status::BadMagic;   return r; }
    if (buf[2] != kVersion)                       { r.status = Status::BadVersion; return r; }
    const std::uint8_t count = buf[3];
    r.seq = load<std::uint32_t>(buf + 4);
    r.ts_ns = load<std::uint64_t>(buf + 8);
    std::size_t off = kHeaderSize;                // invariant: off <= n, so (n - off) never underflows
    for (std::uint8_t i = 0; i < count; ++i) {
        if (n - off < 2)                          { r.status = Status::Truncated;  break; }
        const std::uint8_t type = buf[off], len = buf[off + 1];
        if (len < 2)                              { r.status = Status::BadLength;  break; }
        if (len > n - off)                        { r.status = Status::Truncated;  break; }
        const std::uint8_t* m = buf + off;
        switch (type) {
            case kTypeAdd:    if (len != kAddSize)    { r.status = Status::BadLength; goto done; } h.on_add(AddView{m});       break;
            case kTypeModify: if (len != kModifySize) { r.status = Status::BadLength; goto done; } h.on_modify(ModifyView{m}); break;
            case kTypeCancel: if (len != kCancelSize) { r.status = Status::BadLength; goto done; } h.on_cancel(CancelView{m}); break;
            default: ++r.unknown; break;          // forward compatible: skip what we do not know
        }
        ++r.msgs; off += len;
    }
done:
    r.consumed = off;
    if (r.status == Status::Ok && off != n) r.status = Status::TrailingBytes;
    return r;
}

// ------------------------------------------------------------------ builder (tests, generator, replay tool)
class PacketBuilder {
public:
    PacketBuilder(std::uint8_t* buf, std::size_t cap, std::uint32_t seq, std::uint64_t ts_ns) : b_(buf), cap_(cap < kMaxPacket ? cap : kMaxPacket), seq_(seq), ts_(ts_ns) {}
    bool add(Side s, std::int32_t price, std::uint32_t qty, std::uint64_t id) {
        std::uint8_t* m = next(kTypeAdd, kAddSize); if (!m) return false;
        m[2] = std::uint8_t(s); store<std::int32_t>(m + 4, price); store<std::uint64_t>(m + 8, id); store<std::uint32_t>(m + 16, qty); return true; }
    bool modify(std::uint64_t id, std::uint32_t new_qty) {
        std::uint8_t* m = next(kTypeModify, kModifySize); if (!m) return false;
        store<std::uint32_t>(m + 4, new_qty); store<std::uint64_t>(m + 8, id); return true; }
    bool cancel(std::uint64_t id) {
        std::uint8_t* m = next(kTypeCancel, kCancelSize); if (!m) return false;
        store<std::uint64_t>(m + 8, id); return true; }
    std::size_t finish() {                        // writes the header; returns total packet size
        store<std::uint16_t>(b_, kMagic); b_[2] = kVersion; b_[3] = count_; store<std::uint32_t>(b_ + 4, seq_); store<std::uint64_t>(b_ + 8, ts_); return off_; }
    std::uint8_t count() const { return count_; }
private:
    std::uint8_t* next(std::uint8_t type, std::size_t len) {
        if (count_ == 255 || off_ + len > cap_) return nullptr;
        std::uint8_t* m = b_ + off_; std::memset(m, 0, len); m[0] = type; m[1] = std::uint8_t(len); off_ += len; ++count_; return m; }
    std::uint8_t* b_; std::size_t cap_, off_ = kHeaderSize; std::uint8_t count_ = 0; std::uint32_t seq_; std::uint64_t ts_;
};

}  // namespace feed
