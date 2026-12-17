// Component micro-benchmarks on REAL messages: JSON decode (scanner vs simdjson) and book update
// (sorted arrays vs std::map vs direct-indexed ladder). Implementations are timed on the same
// messages in interleaved rounds so that frequency drift and cache state affect all equally.
//
// usage: unzip -p book.zip | head -N | bench_components SYMBOL TICK LOT
#include <cstdio>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "hft/core/clock.hpp"
#include "hft/core/histogram.hpp"
#include "hft/md/book.hpp"
#include "hft/md/bybit_parser.hpp"

using namespace hft;

namespace {

struct MapBook {
  std::map<Ticks, std::uint32_t, std::greater<>> bids;
  std::map<Ticks, std::uint32_t> asks;
  template <class M>
  static void set(M& m, const Level& l) {
    if (l.qty) m[l.px] = l.qty; else m.erase(l.px);
  }
  void apply(const MdMsg& m) {
    if (m.h.type == MsgType::Snapshot) { bids.clear(); asks.clear(); }
    for (const Level& l : m.bids()) set(bids, l);
    for (const Level& l : m.asks()) set(asks, l);
  }
  Ticks touch() const { return bids.begin()->first + asks.begin()->first; }
};

// Direct-indexed ladder: O(1) updates, but the best price must be searched for when it empties.
struct LadderBook {
  static constexpr std::size_t kSpan = 1 << 14;
  std::vector<std::uint32_t> bid = std::vector<std::uint32_t>(kSpan), ask = std::vector<std::uint32_t>(kSpan);
  Ticks base = 0, best_bid = 0, best_ask = 0;
  bool ok = true;
  void apply(const MdMsg& m) {
    if (m.h.type == MsgType::Snapshot) {
      std::fill(bid.begin(), bid.end(), 0);
      std::fill(ask.begin(), ask.end(), 0);
      base = m.levels[0].px - static_cast<Ticks>(kSpan / 2);
      best_bid = base;
      best_ask = base + static_cast<Ticks>(kSpan) - 1;
    }
    for (const Level& l : m.bids()) {
      const auto i = static_cast<std::size_t>(l.px - base);
      if (i >= kSpan) { ok = false; continue; }
      bid[i] = l.qty;
      if (l.qty && l.px > best_bid) best_bid = l.px;
      else if (!l.qty && l.px == best_bid) while (best_bid > base && !bid[static_cast<std::size_t>(best_bid - base)]) --best_bid;
    }
    for (const Level& l : m.asks()) {
      const auto i = static_cast<std::size_t>(l.px - base);
      if (i >= kSpan) { ok = false; continue; }
      ask[i] = l.qty;
      if (l.qty && l.px < best_ask) best_ask = l.px;
      else if (!l.qty && l.px == best_ask) while (best_ask < base + static_cast<Ticks>(kSpan) - 1 && !ask[static_cast<std::size_t>(best_ask - base)]) ++best_ask;
    }
  }
  Ticks touch() const { return best_bid + best_ask; }
};

void report(const char* name, const LatencyHistogram& h) {
  std::printf("%-26s n=%-8lu mean=%-7.0f p50=%-6lu p90=%-6lu p99=%-6lu p99.9=%-7lu max=%lu ns\n", name, h.count(), h.mean(),
              h.percentile(.5), h.percentile(.9), h.percentile(.99), h.percentile(.999), h.max());
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) { std::cerr << "usage: bench_components SYMBOL TICK LOT < lines.json\n"; return 2; }
  const auto spec = InstrumentSpec::make(argv[1], std::stod(argv[2]), std::stod(argv[3]));
  std::vector<std::string> lines;
  std::ios::sync_with_stdio(false);
  std::size_t bytes = 0;
  for (std::string l; std::getline(std::cin, l);) { bytes += l.size(); l.reserve(l.size() + simdjson::SIMDJSON_PADDING); lines.push_back(std::move(l)); }
  if (lines.empty()) return 1;

  const double k = TscScale::ns_per_tick();
  LatencyHistogram overhead, fast, simd, flat, tree, ladder;
  for (int i = 0; i < 200'000; ++i) { const auto a = tsc_fenced(); const auto b = tsc_fenced(); overhead.record(static_cast<std::uint64_t>(static_cast<double>(b - a) * k)); }

  auto m1 = std::make_unique<MdMsg>(), m2 = std::make_unique<MdMsg>();
  auto l2 = std::make_unique<L2Book>();
  MapBook mb;
  LadderBook lb;
  simdjson::ondemand::parser parser;
  auto resolve = [&](std::string_view s) { return s == spec.symbol ? 0 : -1; };
  auto time = [&](LatencyHistogram& h, auto&& fn) {
    const auto a = tsc_fenced();
    fn();
    const auto b = tsc_fenced();
    h.record(static_cast<std::uint64_t>(static_cast<double>(b - a) * k));
  };
  std::uint64_t mismatches = 0;
  std::int64_t sink = 0;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string& s = lines[i];
    auto do_fast = [&] { time(fast, [&] { parse_bybit_fast(s, &spec, resolve, 0, *m1, [](const MdMsg&) {}); }); };
    auto do_simd = [&] { time(simd, [&] { parse_bybit_simdjson(parser, s, s.capacity(), spec, *m2); }); };
    if (i & 1) { do_fast(); do_simd(); } else { do_simd(); do_fast(); }
    if (m1->byte_size() != m2->byte_size() || std::memcmp(m1.get(), m2.get(), m1->byte_size()) != 0) ++mismatches;
    time(flat, [&] { l2->apply(*m1); sink += l2->bid().px + l2->ask().px; });
    time(tree, [&] { mb.apply(*m1); sink += mb.touch(); });
    time(ladder, [&] { lb.apply(*m1); sink += lb.touch(); });
    if (l2->bid().px + l2->ask().px != mb.touch() || (lb.ok && lb.touch() != mb.touch())) ++mismatches;
  }
  std::printf("%s: %zu messages, mean %.0f bytes, parser/book mismatches: %lu, ladder in range: %s (checksum %ld)\n", argv[1], lines.size(),
              static_cast<double>(bytes) / static_cast<double>(lines.size()), mismatches, lb.ok ? "yes" : "NO", sink);
  report("timer overhead", overhead);
  report("decode: scanner", fast);
  report("decode: simdjson", simd);
  report("book: sorted arrays", flat);
  report("book: std::map", tree);
  report("book: ladder", ladder);
  return mismatches ? 1 : 0;
}
