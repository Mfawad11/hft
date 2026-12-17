// Normalised market data message. The in-memory layout IS the on-disk layout, so historical replay
// hands out pointers into an mmap (zero copy) and the live path runs the same code.
#pragma once
#include <cstddef>
#include <cstring>
#include <span>

#include "hft/core/types.hpp"

namespace hft {

enum class MsgType : std::uint8_t { Snapshot = 1, Delta = 2, Trade = 3, Bbo = 4, Disconnect = 5 };

inline constexpr std::uint8_t kFlagAggressorSell = 1;  // Trade: taker was the seller
inline constexpr std::uint8_t kFlagRpi = 2;            // Trade against a hidden retail (RPI) order

struct Level {
  Ticks px;
  std::uint32_t qty;  // lots; the parser rejects values that do not fit
};
static_assert(sizeof(Level) == 8);

struct MsgHeader {
  Nanos exch_ns;      // matching-engine time
  Nanos pub_ns;       // historical: venue publish time. live: local receive time
  std::uint64_t seq;  // book: venue update id. trades: 0
  std::uint16_t n_bids;
  std::uint16_t n_asks;
  MsgType type;
  InstrId instr;
  std::uint8_t flags;
  std::uint8_t reserved;
};
static_assert(sizeof(MsgHeader) == 32);

inline constexpr std::size_t kMaxMsgLevels = 1024;

// Header followed by n_bids + n_asks levels. A Trade stores its print in level 0 (n_bids == 1).
struct MdMsg {
  MsgHeader h;
  Level levels[kMaxMsgLevels];

  std::span<const Level> bids() const { return {levels, h.n_bids}; }
  std::span<const Level> asks() const { return {levels + h.n_bids, h.n_asks}; }
  std::size_t byte_size() const {
    return sizeof(MsgHeader) + sizeof(Level) * (std::size_t{h.n_bids} + h.n_asks);
  }
  Side aggressor() const { return (h.flags & kFlagAggressorSell) ? Side::Sell : Side::Buy; }
  bool is_book() const { return h.type == MsgType::Snapshot || h.type == MsgType::Delta || h.type == MsgType::Bbo; }
};

}  // namespace hft
