// L2 order book: two contiguous arrays per side, sorted so the best level is at the END.
// Most updates land near the touch, so an insert/erase moves only a few trailing elements and the
// touch is a single load. See docs/benchmarks.md for the comparison with std::map.
#pragma once
#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>

#include "hft/md/message.hpp"

namespace hft {

class BookSide {
 public:
  static constexpr std::size_t kCap = 1024;
  explicit BookSide(Side s) : mul_(s == Side::Buy ? 1 : -1) {}

  void clear() { n_ = 0; }
  std::size_t size() const { return n_; }
  bool empty() const { return n_ == 0; }
  // Level i counted from the touch (0 = best).
  Level at(std::size_t i) const { assert(i < n_); return {key_[n_ - 1 - i] * mul_, qty_[n_ - 1 - i]}; }
  Level best() const { return at(0); }

  std::uint32_t qty_at(Ticks px) const {
    const std::size_t i = find(px * mul_);
    return (i > 0 && key_[i - 1] == px * mul_) ? qty_[i - 1] : 0;
  }

  // qty == 0 deletes. Returns false if capacity would be exceeded (the caller must resync).
  bool set(Ticks px, std::uint32_t qty) {
    const Ticks k = px * mul_;
    const std::size_t i = find(k);  // number of keys <= k
    const bool exists = i > 0 && key_[i - 1] == k;
    if (exists) {
      if (qty) { qty_[i - 1] = qty; return true; }
      const std::size_t tail = n_ - i;
      std::memmove(&key_[i - 1], &key_[i], tail * sizeof key_[0]);
      std::memmove(&qty_[i - 1], &qty_[i], tail * sizeof qty_[0]);
      --n_;
      return true;
    }
    if (!qty) return true;  // delete of an unknown level is legal on this venue
    if (n_ == kCap) return false;
    const std::size_t tail = n_ - i;
    std::memmove(&key_[i + 1], &key_[i], tail * sizeof key_[0]);
    std::memmove(&qty_[i + 1], &qty_[i], tail * sizeof qty_[0]);
    key_[i] = k;
    qty_[i] = qty;
    ++n_;
    return true;
  }

 private:
  // Linear probe from the touch for the common case, binary search beyond it.
  std::size_t find(Ticks k) const {
    constexpr std::size_t kProbe = 16;
    std::size_t i = n_;
    const std::size_t lo = n_ > kProbe ? n_ - kProbe : 0;
    while (i > lo) {
      if (key_[i - 1] <= k) return i;
      --i;
    }
    if (i == 0) return 0;
    return static_cast<std::size_t>(std::upper_bound(key_.data(), key_.data() + i, k) - key_.data());
  }

  std::size_t n_ = 0;
  Ticks mul_;
  std::array<Ticks, kCap> key_{};
  std::array<std::uint32_t, kCap> qty_{};
};

enum class BookStatus : std::uint8_t { Ok, AwaitingSnapshot, SequenceGap, Duplicate, Crossed, Overflow };

class L2Book {
 public:
  // Applies a message. Anything other than Ok/Duplicate leaves the book invalid until the next
  // snapshot: consumers must check valid() and never trade on a book with a known hole in it.
  BookStatus apply(const MdMsg& m) {
    const MsgHeader& h = m.h;
    if (h.type == MsgType::Snapshot || h.type == MsgType::Bbo) {
      bids_.clear();
      asks_.clear();
    } else {
      if (!valid_) return BookStatus::AwaitingSnapshot;
      if (h.seq <= seq_) return BookStatus::Duplicate;
      if (h.seq != seq_ + 1) { valid_ = false; return BookStatus::SequenceGap; }
    }
    for (const Level& l : m.bids()) if (!bids_.set(l.px, l.qty)) return invalidate(BookStatus::Overflow);
    for (const Level& l : m.asks()) if (!asks_.set(l.px, l.qty)) return invalidate(BookStatus::Overflow);
    seq_ = h.seq;
    exch_ns_ = h.exch_ns;
    if (bids_.empty() || asks_.empty() || bids_.best().px >= asks_.best().px) return invalidate(BookStatus::Crossed);
    valid_ = true;
    return BookStatus::Ok;
  }
  void invalidate() { valid_ = false; }

  bool valid() const { return valid_; }
  std::uint64_t seq() const { return seq_; }
  Nanos exch_ns() const { return exch_ns_; }
  const BookSide& bids() const { return bids_; }
  const BookSide& asks() const { return asks_; }
  const BookSide& side(Side s) const { return s == Side::Buy ? bids_ : asks_; }
  Level bid() const { return bids_.best(); }
  Level ask() const { return asks_.best(); }
  double mid() const { return 0.5 * (static_cast<double>(bid().px) + ask().px); }

 private:
  BookStatus invalidate(BookStatus s) { valid_ = false; return s; }
  BookSide bids_{Side::Buy};
  BookSide asks_{Side::Sell};
  std::uint64_t seq_ = 0;
  Nanos exch_ns_ = 0;
  bool valid_ = false;
};

}  // namespace hft
