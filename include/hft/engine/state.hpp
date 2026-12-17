// Dashboard state. The engine thread fills one flat StateSnapshot (no allocation, about a microsecond)
// and hands it to the publisher thread, which turns it into the state.json of docs/contracts.md.
#pragma once
#include <array>
#include <optional>
#include <string>

#include "hft/engine/engine.hpp"
#include "hft/sim/recorder.hpp"

namespace hft {

struct FillRecord {
  Nanos recv_ns = 0, exch_ns = 0;
  InstrId instr = 0;
  StrategyId strategy = 0;
  Side side = Side::Buy;
  bool maker = false;
  double px = 0, qty = 0, fee = 0, mid = 0, position_after = 0;
  OrderId order_id = 0;
  std::uint64_t exec_id = 0;
};

struct StateSnapshot {
  static constexpr std::size_t kOrders = 32;
  struct Position { double qty, avg_px, mark, notional, unrealized; };
  struct OrderView { OrderId id; InstrId instr; Side side; StrategyId strategy; OrderState state; double px, qty, filled; Nanos age_ns; };
  struct Strategy { double pnl; std::uint64_t fills; bool allocator_suspended, risk_suspended; };
  struct Market { double bid, ask; const char* regime; bool valid; Nanos age_ns; };

  Nanos ts_ns = 0;
  double equity = 0;
  Pnl pnl;
  std::uint64_t fills = 0;
  TripStats trips;
  std::array<Position, kMaxInstruments> positions{};
  std::array<Market, kMaxInstruments> market{};
  std::array<OrderView, kOrders> orders{};
  std::size_t n_orders = 0;
  std::array<Strategy, kMaxStrategies> strategies{};
  RiskState risk_state = RiskState::Disarmed;
  KillReason kill_reason = KillReason::None;
  std::array<RiskEngine::LimitUse, 8> limits{};
  std::array<RiskEngine::Breaker, 4> breakers{};
  std::array<std::uint64_t, static_cast<std::size_t>(RiskReject::Count)> rejects{};

  static void fill(StateSnapshot& s, const Engine& e, Nanos now) {
    const EngineConfig& c = e.config();
    s.ts_ns = now;
    s.pnl = e.ledger().portfolio_pnl(e.marks());
    s.equity = c.capital + s.pnl.net();
    s.fills = e.ledger().portfolio_fills();
    s.trips = e.ledger().portfolio_trips();
    s.n_orders = 0;
    for (std::size_t i = 0; i < c.specs.size(); ++i) {
      const auto id = static_cast<InstrId>(i);
      const InstrumentSpec& spec = c.specs[i];
      const PositionBook& p = e.ledger().net(id);
      const double mark = e.marks()[i];
      s.positions[i] = {spec.qty(p.position()), spec.price(p.avg_px()), spec.price(mark), p.position() ? e.ledger().notional(id, mark) : 0.0, p.position() ? p.pnl(mark).unrealized : 0.0};
      const L2Book& b = e.book(id);
      const bool ok = b.valid();
      s.market[i] = {ok ? spec.price(b.bid().px) : 0, ok ? spec.price(b.ask().px) : 0, i < c.n_traded ? regime_label(e.regime(id).state()) : "Leader", ok, now - e.last_book_ns(id)};
      e.orders().for_each_open(id, [&](const Order& o) {
        if (s.n_orders == kOrders) return;
        s.orders[s.n_orders++] = {o.req.id, id, o.req.side, o.req.strategy, o.state, spec.price(o.req.px), spec.qty(o.req.qty), spec.qty(o.cum_qty), now - o.sent_ns};
      });
    }
    for (std::size_t k = 0; k < c.strategies.size(); ++k) {
      const auto id = static_cast<StrategyId>(k);
      s.strategies[k] = {e.ledger().strategy_pnl(id, e.marks()).net(), e.ledger().strategy_fills(id), e.allocator().suspended(id), e.risk().strategy_suspended(id)};
    }
    s.risk_state = e.risk().state();
    s.kill_reason = e.risk().kill_reason();
    s.limits = e.risk().limit_usage();
    s.breakers = e.risk().breakers();
    for (std::size_t r = 0; r < s.rejects.size(); ++r) s.rejects[r] = e.risk().rejects(static_cast<RiskReject>(r));
  }
};

struct FeedView { bool connected = false; std::uint64_t reconnects = 0, gaps = 0, messages = 0; double clock_offset_ms = 0; };

inline const char* order_state_name(OrderState s) {
  constexpr const char* n[] = {"Free", "PendingNew", "Live", "PendingCancel", "Unknown", "Filled", "Cancelled", "Rejected"};
  return n[static_cast<int>(s)];
}

template <class Recent>
std::string state_json(const StateSnapshot& s, const EngineConfig& c, const std::string& mode, const std::string& run_id, Nanos started, std::uint64_t config_hash,
                       const Recent& recent_fills, const std::map<std::string, LatencyHistogram>& latency, const FeedView& feed) {
  const auto strategy = [&](StrategyId id) { return id < c.strategies.size() ? c.strategies[id] : std::string("none"); };
  const auto maybe = [](sim::JsonWriter& j, std::string_view k, const std::optional<double>& v) {
    if (v) j.field(k, *v);
    else j.key(k).null();
  };
  char hash[17];
  std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(config_hash));
  sim::JsonWriter j;
  j.begin_object().field("schema", 1).field("mode", mode).field("run_id", run_id).field("ts_ns", s.ts_ns).field("started_ns", started).field("config_hash", hash);
  j.key("trading").begin_object().field("capital", c.capital).field("equity", s.equity).field("realized", s.pnl.realized).field("unrealized", s.pnl.unrealized);
  j.field("fees", s.pnl.fees).field("funding", s.pnl.funding).field("fills", s.fills);
  maybe(j, "win_rate", s.trips.win_rate());
  maybe(j, "profit_factor", s.trips.profit_factor());
  j.key("positions").begin_array();
  for (std::size_t i = 0; i < c.n_traded; ++i) {
    const auto& p = s.positions[i];
    j.begin_object().field("symbol", c.specs[i].symbol).field("qty", p.qty).field("avg_px", p.avg_px).field("mark", p.mark).field("notional", p.notional).field("unrealized", p.unrealized).end_object();
  }
  j.end_array().key("orders").begin_array();
  for (std::size_t i = 0; i < s.n_orders; ++i) {
    const auto& o = s.orders[i];
    j.begin_object().field("id", o.id).field("symbol", c.specs[o.instr].symbol).field("side", to_string(o.side)).field("px", o.px).field("qty", o.qty).field("filled", o.filled);
    j.field("state", order_state_name(o.state)).field("strategy", strategy(o.strategy)).field("age_ms", static_cast<double>(o.age_ns) * 1e-6).end_object();
  }
  j.end_array().key("recent_fills").begin_array();
  for (const FillRecord& f : recent_fills) {
    j.begin_object().field("ts_ns", f.recv_ns).field("symbol", c.specs[f.instr].symbol).field("side", to_string(f.side)).field("px", f.px).field("qty", f.qty).field("fee", f.fee);
    j.field("maker", f.maker).field("strategy", strategy(f.strategy)).end_object();
  }
  j.end_array().end_object().key("strategies").begin_array();
  for (std::size_t k = 0; k < c.strategies.size(); ++k) {
    const auto& t = s.strategies[k];
    j.begin_object().field("name", c.strategies[k]).field("pnl", t.pnl).field("fills", t.fills).field("enabled", !(t.allocator_suspended || t.risk_suspended)).key("suspended_reason");
    if (t.risk_suspended) j.value("daily loss limit");
    else if (t.allocator_suspended) j.value("negative realised markout");
    else j.null();
    j.end_object();
  }
  j.end_array().key("risk").begin_object().field("state", to_string(s.risk_state)).field("kill_reason", to_string(s.kill_reason)).key("limits").begin_array();
  for (const auto& l : s.limits) j.begin_object().field("name", l.name).field("value", l.value).field("limit", l.limit).field("unit", l.unit).end_object();
  j.end_array().key("breakers").begin_array();
  for (const auto& b : s.breakers) j.begin_object().field("name", b.name).field("tripped", b.tripped).end_object();
  j.end_array().key("rejects").begin_object();
  for (std::size_t r = 1; r < s.rejects.size(); ++r) if (s.rejects[r]) j.field(to_string(static_cast<RiskReject>(r)), s.rejects[r]);
  j.end_object().end_object().key("latency");
  sim::write_latency(j, latency);
  j.key("market").begin_array();
  for (std::size_t i = 0; i < c.specs.size(); ++i) {
    const auto& m = s.market[i];
    j.begin_object().field("symbol", c.specs[i].symbol).field("bid", m.bid).field("ask", m.ask).field("spread_bps", m.valid ? (m.ask - m.bid) / (0.5 * (m.ask + m.bid)) * 1e4 : 0.0);
    j.field("regime", m.regime).field("book_valid", m.valid).field("age_ms", static_cast<double>(m.age_ns) * 1e-6).end_object();
  }
  j.end_array().key("feed").begin_object().field("connected", feed.connected).field("reconnects", feed.reconnects).field("gaps", feed.gaps).field("messages", feed.messages);
  j.field("clock_offset_ms", feed.clock_offset_ms).end_object().end_object();
  return j.str() + "\n";
}

}  // namespace hft
