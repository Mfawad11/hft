// Per-message stage timing. The engine thread only writes one small POD per message; aggregation into
// histograms happens elsewhere (publisher thread, or the benchmark after the run).
#pragma once
#include <array>
#include <cstdint>

#include "hft/core/histogram.hpp"

namespace hft {

enum class Stage : std::uint8_t { Feed, Parse, Queue, Book, Features, Decide, Risk, Submit, TickToOrder, OrderAck, Count };
inline constexpr std::size_t kNumStages = static_cast<std::size_t>(Stage::Count);
inline constexpr std::array<const char*, kNumStages> kStageNames = {"feed", "parse", "queue", "book", "features", "decide", "risk", "submit", "tick_to_order", "order_ack"};

// Duration per stage; 0 = stage not exercised by this message. The engine fills in TSC ticks and
// to_ns() converts them; drivers then add the wall-clock stages (feed, queue, tick_to_order) in ns.
struct LatencySample {
  std::array<std::uint64_t, kNumStages> v{};
  std::uint64_t& operator[](Stage s) { return v[static_cast<std::size_t>(s)]; }
  std::uint64_t operator[](Stage s) const { return v[static_cast<std::size_t>(s)]; }
  void to_ns(double ns_per_tick) {
    for (auto& x : v) if (x) x = static_cast<std::uint64_t>(static_cast<double>(x) * ns_per_tick) + 1;  // never 0: it ran
  }
};

struct StageHistograms {
  std::array<LatencyHistogram, kNumStages> h;
  void add(const LatencySample& s) {  // ns
    for (std::size_t i = 0; i < kNumStages; ++i) if (s.v[i]) h[i].record(s.v[i]);
  }
  LatencyHistogram& operator[](Stage s) { return h[static_cast<std::size_t>(s)]; }
};

}  // namespace hft
