// Synthetic market data: enough structure to exercise every code path, no claim to realism.
//
// One latent log price per instrument follows a common random walk plus its own noise. The leader prints
// trades around its latent price at once; a follower's quotes track its latent price with a lag, one tick
// wide. Use it for tests, demos and CI. It must never be used to judge a strategy: whatever edge exists
// here was put in by this file.
#pragma once
#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "hft/md/event_log.hpp"
#include "hft/sim/sim_exchange.hpp"

namespace hft::sim {

struct SyntheticConfig {
  Nanos start_ns = 0;
  Nanos duration = 600 * kSecond;
  double vol_bps = 0.8;         // common volatility, bps per sqrt(second)
  double own_vol_bps = 0.3;     // idiosyncratic
  double follower_lag_s = 0.5;  // how slowly a follower's quotes approach its latent price
  double trades_per_s = 4.0;
  int depth_levels = 25;
  Nanos snapshot_every = 10 * kSecond;  // full book instead of a delta, as after a re-subscription
  bool leader_quotes = false;   // also write the leader's best bid and offer. Does not change its trades
  std::uint64_t seed = 1;
};

// Writes one event log per instrument; prices[i] is the starting price, `leader` an index or -1.
inline void write_synthetic(const SyntheticConfig& c, std::span<const InstrumentSpec> specs, std::span<const double> prices,
                            int leader, std::span<const std::string> paths) {
  if (specs.size() != prices.size() || specs.size() != paths.size()) throw std::invalid_argument("synthetic: one price and one path per instrument");
  constexpr Nanos kStep = 100 * kMilli;
  const double dt = 0.1;
  struct Market {
    Market(const std::string& path, const InstrumentSpec& spec, std::uint64_t seed, std::uint64_t id) : log(path, spec), rng(seed, 10 + id) {}
    EventLogWriter log;
    Rng rng;
    double latent = 0, quoted = 0;
    Ticks bid = 0;
    std::map<Ticks, std::uint32_t> shown[2];
    std::uint64_t seq = 0;
  };
  std::vector<std::unique_ptr<Market>> m;
  for (std::size_t i = 0; i < specs.size(); ++i) {
    m.push_back(std::make_unique<Market>(paths[i], specs[i], c.seed, i));
    m[i]->latent = m[i]->quoted = std::log(prices[i] / specs[i].tick_size);
    m[i]->bid = static_cast<Ticks>(std::floor(std::exp(m[i]->latent)));
  }
  Rng common(c.seed, 9);
  auto msg = std::make_unique<MdMsg>();
  auto header = [&](Nanos t, MsgType type, std::uint64_t seq) {
    msg->h = {};
    msg->h.exch_ns = t;
    msg->h.pub_ns = t + 2 * kMilli;
    msg->h.type = type;
    msg->h.seq = seq;
  };
  const auto steps = c.duration / kStep;
  for (Nanos k = 0; k < steps; ++k) {
    const Nanos t0 = c.start_ns + k * kStep;
    const double shock = common.normal() * c.vol_bps * 1e-4 * std::sqrt(dt);
    for (std::size_t i = 0; i < m.size(); ++i) {
      Market& x = *m[i];
      const bool leads = static_cast<int>(i) == leader;
      x.latent += shock + x.rng.normal() * c.own_vol_bps * 1e-4 * std::sqrt(dt);
      x.quoted += leads ? x.latent - x.quoted : (x.latent - x.quoted) * std::min(1.0, dt / c.follower_lag_s);

      // Prints inside the step, at the quotes that are standing, pushed towards the latent price.
      const double pull = std::clamp((std::exp(x.latent) - static_cast<double>(x.bid) - 0.5), -1.0, 1.0);
      std::vector<Nanos> times;
      const double rate = c.trades_per_s * (leads ? 3 : 1);
      for (double at = x.rng.exponential(1.0 / rate); at < dt; at += x.rng.exponential(1.0 / rate)) times.push_back(t0 + static_cast<Nanos>(at * 1e9));
      if (k > 0) for (const Nanos at : times) {
        const bool sell = x.rng.uniform() > 0.5 + 0.4 * pull;
        const auto cash = 20.0 + x.rng.exponential(400.0);
        header(at, MsgType::Trade, 0);
        msg->h.n_bids = 1;
        msg->h.flags = sell ? kFlagAggressorSell : 0;
        const Ticks px = sell ? x.bid : x.bid + 1;
        msg->levels[0] = {px, static_cast<std::uint32_t>(std::max(1.0, cash / specs[i].notional(px, 1)))};
        x.log.write(*msg);
      }

      // Quotes move only when the quoted price has clearly left the current tick, as large-tick markets do.
      const double q = std::exp(x.quoted);
      if (q < static_cast<double>(x.bid) - 0.1 || q > static_cast<double>(x.bid) + 1.1) x.bid = static_cast<Ticks>(std::floor(q));
      if (leads && !c.leader_quotes) continue;
      std::map<Ticks, std::uint32_t> fresh[2];
      const int levels = leads ? 1 : c.depth_levels;
      Rng depth(c.seed ^ static_cast<std::uint64_t>(k), 100 + i);  // separate stream: quotes never shift the trades
      for (int s = 0; s < 2; ++s)
        for (int l = 0; l < levels; ++l) {
          const Ticks px = s == 0 ? x.bid - l : x.bid + 1 + l;
          const auto old = x.shown[s].find(px);
          if (px <= 0) break;
          const double lot = specs[i].notional(px, 1);
          std::uint32_t lots = old != x.shown[s].end() ? old->second : 0;
          if (lots == 0 || depth.uniform() < 0.3) lots = static_cast<std::uint32_t>(std::max(1.0, (500 + depth.exponential(3000.0)) / lot));
          fresh[s][px] = lots;
        }
      const bool full = !leads && (k * kStep) % c.snapshot_every == 0;
      header(t0 + kStep, leads ? MsgType::Bbo : full ? MsgType::Snapshot : MsgType::Delta, ++x.seq);
      std::size_t n = 0;
      for (int s = 0; s < 2; ++s) {
        const std::size_t first = n;
        if (!leads && !full) for (const auto& [px, qty] : x.shown[s]) if (!fresh[s].count(px)) msg->levels[n++] = {px, 0};
        for (const auto& [px, qty] : fresh[s]) {
          const auto old = x.shown[s].find(px);
          if (leads || full || old == x.shown[s].end() || old->second != qty) msg->levels[n++] = {px, qty};
        }
        (s == 0 ? msg->h.n_bids : msg->h.n_asks) = static_cast<std::uint16_t>(n - first);
        x.shown[s] = std::move(fresh[s]);
      }
      x.log.write(*msg);
    }
  }
  for (auto& x : m) x->log.finalise();
}

}  // namespace hft::sim
