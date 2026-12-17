// Helpers shared by the programs that run the engine: dates, configuration echo, run summary.
#pragma once
#include <chrono>
#include <cstdio>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "hft/engine/engine.hpp"
#include "hft/sim/recorder.hpp"
#include "hft/sim/replay.hpp"

namespace hft {

inline std::string utc_string(Nanos t) {
  using namespace std::chrono;
  const sys_time<seconds> s{seconds{t / kSecond}};
  const auto day = floor<days>(s);
  const year_month_day d{day};
  const hh_mm_ss h{s - day};
  char b[32];
  std::snprintf(b, sizeof b, "%04d-%02u-%02uT%02ld:%02ld:%02ldZ", static_cast<int>(d.year()), static_cast<unsigned>(d.month()),
                static_cast<unsigned>(d.day()), static_cast<long>(h.hours().count()), static_cast<long>(h.minutes().count()), static_cast<long>(h.seconds().count()));
  return b;
}

inline std::vector<std::string> date_range(const std::string& from, const std::string& to) {
  const Nanos a = parse_utc(from), b = parse_utc(to);
  if (b < a) throw std::runtime_error("data.to is before data.from");
  std::vector<std::string> out;
  for (Nanos t = a; t <= b; t += kDay) out.push_back(utc_string(t).substr(0, 10));
  return out;
}

// The effective configuration, overrides included, in a form Config::parse reads back.
inline std::string to_ini(const Config& c) {
  std::map<std::string, std::string> sections;
  std::istringstream in(c.canonical());
  for (std::string line; std::getline(in, line);) {
    const auto dot = line.find('.'), eq = line.find('=');
    sections[line.substr(0, dot)] += line.substr(dot + 1, eq - dot - 1) + " = " + line.substr(eq + 1) + "\n";
  }
  std::string out;
  for (const auto& [name, body] : sections) out += "[" + name + "]\n" + body + "\n";
  return out;
}

inline double turnover(const Engine& e) {
  double v = 0;
  for (std::size_t i = 0; i < e.config().n_traded; ++i) v += e.ledger().net(static_cast<InstrId>(i)).turnover();
  return v;
}

inline RunSummary summarise(const Engine& e) {
  RunSummary s;
  const ExecCounters& x = e.execution().counters();
  s.orders = x.orders_sent;
  s.acks = e.ack_latency().count();
  for (std::size_t r = 0; r < 8; ++r) s.rejects += e.venue_rejects(static_cast<VenueReason>(r));
  s.cancels = x.cancels_sent;
  s.fills = e.ledger().portfolio_fills();
  for (std::size_t r = 1; r < static_cast<std::size_t>(RiskReject::Count); ++r)
    if (const auto n = e.risk().rejects(static_cast<RiskReject>(r))) s.risk_rejects[to_string(static_cast<RiskReject>(r))] = n;
  const auto& f = e.feed();
  s.feed_faults = {{"gaps", f.gaps}, {"disconnects", f.disconnects}, {"duplicates", f.duplicates}, {"crossed", f.crossed}};
  for (std::size_t i = 0; i < e.config().n_traded; ++i) {
    const auto& r = e.regime(static_cast<InstrId>(i));
    if (r.total_seconds() <= 0) continue;
    for (std::size_t k = 0; k < kNumRegimeFlags; ++k) s.regime_occupancy[e.config().specs[i].symbol + "." + kRegimeFlagNames[k]] = r.occupancy_seconds()[k] / r.total_seconds();
    s.regime_occupancy[e.config().specs[i].symbol + ".normal"] = r.normal_seconds() / r.total_seconds();
  }
  s.extra["post_only_rejects"] = static_cast<double>(e.venue_rejects(VenueReason::PostOnlyWouldCross));
  s.extra["decisions"] = static_cast<double>(e.decisions());
  s.extra["order_timeouts"] = static_cast<double>(x.timeouts);
  return s;
}

}  // namespace hft
