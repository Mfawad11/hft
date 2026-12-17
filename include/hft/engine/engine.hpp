// The trading engine: one thread, one call per event, no clock, no locks, no I/O.
//
//   market data -> book -> features -> regime -> strategies -> allocator -> execution -> risk -> gateway
//
// Backtest, paper and live run this same object. What differs is the driver that calls it and the
// IOrderGateway behind it. Everything observable leaves through IEngineObserver (fills, equity samples,
// alerts) or the read-only accessors.
#pragma once
#include <cmath>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "hft/core/clock.hpp"
#include "hft/core/config.hpp"
#include "hft/engine/interfaces.hpp"
#include "hft/engine/latency.hpp"
#include "hft/exec/execution_engine.hpp"
#include "hft/exec/journal.hpp"
#include "hft/exec/ledger.hpp"
#include "hft/exec/order_manager.hpp"
#include "hft/risk/risk_engine.hpp"
#include "hft/signal/feature_engine.hpp"
#include "hft/signal/regime.hpp"
#include "hft/strategy/allocator.hpp"
#include "hft/strategy/strategies.hpp"

namespace hft {

struct EngineConfig {
  std::vector<InstrumentSpec> specs;  // traded instruments first, then the leader if there is one
  std::size_t n_traded = 0;
  int leader = -1;                    // index into specs, -1 for none
  std::vector<FeeSchedule> fees;      // by instrument, for strategy decisions
  std::vector<std::string> strategies;
  double capital = 0;
  double max_position_notional = 0;   // what strategies aim to stay within; risk enforces its own limit
  Nanos equity_interval = 60 * kSecond;
  Nanos markout_horizon = 10 * kSecond;  // when a fill is judged for strategy allocation
  Nanos max_data_age = 2 * kSecond;      // no quoting on a book older than this (local time)
  Nanos account_poll = 30 * kSecond;     // routine reconciliation even when nothing looks wrong
  Nanos fill_feature_lag = 0;            // see EngineFill::features
  // Whether the leader's order book feeds the features, or only its trades. Must match the data the
  // models were trained on; the archive used for research has BTC trades only.
  bool leader_quotes = false;
  bool keep_feature_history = false;     // research only: costs cache misses on the hot path

  // [engine] symbols, leader, capital, ...; [instrument.<SYM>] tick, lot, min_notional; [fees].
  static EngineConfig from_config(const Config& c) {
    EngineConfig e;
    auto add = [&](const std::string& s) {
      const std::string k = "instrument." + s + ".";
      e.specs.push_back(InstrumentSpec::make(s, c.num(k + "tick"), c.num(k + "lot"), c.num(k + "min_notional", 5.0)));
      e.fees.push_back({c.num("fees." + s + ".maker_bps", c.num("fees.maker_bps")), c.num("fees." + s + ".taker_bps", c.num("fees.taker_bps"))});
    };
    for (const auto& s : c.list("engine.symbols")) add(s);
    e.n_traded = e.specs.size();
    if (const std::string l = c.str("engine.leader", ""); !l.empty()) {
      for (std::size_t i = 0; i < e.n_traded; ++i)
        if (e.specs[i].symbol == l) throw std::runtime_error("engine.leader must not be one of engine.symbols");
      add(l);
      e.leader = static_cast<int>(e.n_traded);
    }
    e.strategies = c.list("strategies.active");
    e.capital = c.num("engine.capital");
    e.max_position_notional = c.num("engine.max_position_notional");
    const auto secs = [&](const char* k, Nanos d) { return static_cast<Nanos>(c.num(k, static_cast<double>(d) * 1e-9) * 1e9); };
    e.equity_interval = secs("engine.equity_interval_s", e.equity_interval);
    e.markout_horizon = secs("engine.markout_horizon_s", e.markout_horizon);
    e.max_data_age = secs("engine.max_data_age_s", e.max_data_age);
    e.account_poll = secs("engine.account_poll_s", e.account_poll);
    e.leader_quotes = c.flag("engine.leader_quotes", false);
    e.keep_feature_history = c.flag("engine.keep_feature_history", false);
    e.fill_feature_lag = static_cast<Nanos>(c.num("engine.fill_feature_lag_ms", 0.0) * 1e6);
    if (e.n_traded == 0 || e.specs.size() > kMaxInstruments) throw std::runtime_error("engine.symbols: unsupported number of instruments");
    if (e.strategies.empty() || e.strategies.size() > kMaxStrategies) throw std::runtime_error("strategies.active: unsupported number of strategies");
    if (!(e.capital > 0) || !(e.max_position_notional > 0) || e.equity_interval <= 0 || e.markout_horizon <= 0 || e.max_data_age <= 0 || e.account_poll <= 0)
      throw std::runtime_error("[engine]: value out of range");
    return e;
  }
};

struct EngineFill {
  const ExecReport& report;
  const InstrumentSpec& spec;
  StrategyId strategy;  // kUnattributed for orders we did not send
  double mid;           // price units, as known locally when the report arrived
  Lots position_after;
  // Features as known at the last moment a cancel could still have prevented this fill, i.e. at local
  // time exch_ns - fill_feature_lag. Null unless keep_feature_history is set.
  const FeatureVector* features;
};

struct EquitySample {
  Nanos ts_ns;
  Pnl pnl;
  double equity, gross_exposure, net_exposure, drawdown;
  std::size_t open_orders;
  std::span<const double> strategy_pnl;
};

class IEngineObserver {
 public:
  virtual ~IEngineObserver() = default;
  virtual void on_fill(const EngineFill&) {}
  virtual void on_equity(const EquitySample&) {}
  virtual void on_alert(std::string_view what, Nanos) {}  // rare, human-relevant state changes
};

class Engine final : public ITradingEngine {
 public:
  struct FeedStats { std::uint64_t books = 0, trades = 0, gaps = 0, disconnects = 0, duplicates = 0, crossed = 0; };

  Engine(const Config& c, IOrderGateway& gateway, IEngineObserver& observer, OrderId first_order_id = 1)
      : cfg_(EngineConfig::from_config(c)), obs_(observer), timed_gw_(gateway, *this),
        oms_(cfg_.specs, first_order_id, OmsConfig::from_config(c)), ledger_(cfg_.specs),
        risk_(RiskLimits::from_config(c), cfg_.specs, cfg_.capital), timed_risk_(risk_, *this),
        exec_(ExecConfig::from_config(c), cfg_.specs, oms_, timed_risk_, timed_gw_),
        alloc_(AllocatorConfig::from_config(c, cfg_.strategies), cfg_.strategies.size()) {
    const InstrumentSpec* leader = cfg_.leader >= 0 ? &cfg_.specs[static_cast<std::size_t>(cfg_.leader)] : nullptr;
    for (std::size_t i = 0; i < cfg_.specs.size(); ++i) {
      auto& in = inst_.emplace_back(std::make_unique<Instrument>(RegimeConfig::from_config(c)));
      if (i < cfg_.n_traded) {
        in->features = std::make_unique<FeatureEngine>(FeatureConfig::from_config(c, cfg_.specs[i].symbol), cfg_.specs[i], leader);
        if (cfg_.keep_feature_history) in->history.resize(kHistory);
      }
    }
    for (std::size_t s = 0; s < cfg_.strategies.size(); ++s)
      strategies_.push_back(make_strategy(cfg_.strategies[s], c, static_cast<StrategyId>(s)));
    intents_.resize(strategies_.size());
    strategy_pnl_.resize(strategies_.size());
    marks_.assign(cfg_.specs.size(), std::numeric_limits<double>::quiet_NaN());
    markouts_.resize(kMarkouts);
  }
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  // Must be called before the first event if crash recovery is wanted.
  void attach_journal(JournalWriter* j) { journal_ = j; exec_.attach_journal(j); }
  // Rebuilds orders, positions and PnL from the journal of a previous process. Call before
  // attach_journal and before the first event. Every order that might still be live becomes Unknown, and
  // trading stays disarmed until a venue snapshot has been reconciled.
  RecoveryReport recover_from(const std::string& journal_path) {
    return recover(journal_path, oms_, ledger_);
  }
  void enable_timing(bool on) { timing_ = on; }
  LatencySample& sample() { return lat_; }

  // ------------------------------------------------------------------------------ market data

  void on_md(const MdMsg& m, Nanos now) override {
    const std::size_t i = m.h.instr;
    if (i >= inst_.size()) return;
    now_ = now;
    if (timing_) { lat_ = {}; stamp_ = tsc_now(); }
    const bool is_leader = static_cast<int>(i) == cfg_.leader;
    Instrument& in = *inst_[i];
    exch_now_ = std::max(exch_now_, m.h.exch_ns);

    if (m.h.type == MsgType::Trade) {
      ++feed_.trades;
      if (is_leader) for (std::size_t f = 0; f < cfg_.n_traded; ++f) inst_[f]->features->on_leader_trade(m);
      else in.features->on_trade(m);
      lap(Stage::Features);
    } else {
      if (is_leader && !cfg_.leader_quotes && m.h.type != MsgType::Disconnect) { ++feed_.books; return; }
      if (m.h.type == MsgType::Disconnect) { ++feed_.disconnects; in.book.invalidate(); }
      else {
        ++feed_.books;
        const BookStatus st = in.book.apply(m);
        if (st == BookStatus::Duplicate) { ++feed_.duplicates; return; }
        if (st == BookStatus::Crossed) ++feed_.crossed;
        else if (st != BookStatus::Ok) ++feed_.gaps;
      }
      lap(Stage::Book);
      risk_.on_book(m.h.instr, in.book, now);
      if (!in.book.valid()) {  // what we think we know about this market is wrong: withdraw first
        if (is_leader) for (std::size_t f = 0; f < cfg_.n_traded; ++f) inst_[f]->features->on_leader_gap();
        else { in.features->on_gap(); withdraw(m.h.instr); }
        service_risk(now);
        return;
      }
      in.last_book = now;
      marks_[i] = in.book.mid();
      if (is_leader) for (std::size_t f = 0; f < cfg_.n_traded; ++f) inst_[f]->features->on_leader_book(in.book);
      else in.features->on_book(in.book, m.h.exch_ns);
      lap(Stage::Features);
    }
    service_risk(now);
    if (is_leader) for (std::size_t f = 0; f < cfg_.n_traded; ++f) decide(static_cast<InstrId>(f), now);
    else decide(m.h.instr, now);
  }

  // ------------------------------------------------------------------------------ order events

  void on_exec(const ExecReport& r) override {
    now_ = std::max(now_, r.recv_ns);
    if (journal_ && !journal_->append_exec(r)) fail("journal write failed");
    const ApplyResult a = oms_.on_exec(r);
    risk_.on_exec(r);
    if (a.status == ApplyStatus::Applied && r.type == ExecType::Ack && a.order) ack_latency_.record(static_cast<std::uint64_t>(std::max<Nanos>(0, r.recv_ns - a.order->sent_ns)));
    if (r.type == ExecType::Reject) ++venue_rejects_[static_cast<std::size_t>(r.reason)];
    if (a.fill_qty > 0) {
      ledger_.on_exec(r, a);
      const InstrId i = a.order->req.instr;
      const Instrument& in = *inst_[i];
      const double mid = in.book.valid() ? in.book.mid() : marks_[i];
      schedule_markout(r, a, i);
      obs_.on_fill({r, cfg_.specs[i], a.order->req.strategy, cfg_.specs[i].price(mid), ledger_.position(i), features_before(in, r.exch_ns - cfg_.fill_feature_lag)});
    }
    service_risk(now_);
  }

  void on_account(const AccountSnapshot& s) override {
    now_ = std::max(now_, s.recv_ns);
    account_pending_ = false;
    if (!s.complete) return;
    if (risk_.state() == RiskState::Disarmed && !first_account_seen_) {
      if (!adopt_start_position(s)) return;  // no mark yet to value an inherited position; ask again later
      first_account_seen_ = true;
    }
    const ReconcileResult r = oms_.reconcile(s, now_);
    if (journal_ && r.applied) journal_->append_reconcile(r, oms_, now_);
    if (risk_.state() == RiskState::Disarmed) {
      if (r.applied && !r.position_mismatch && risk_.arm(s, now_)) obs_.on_alert("risk engine armed against a reconciled account", now_);
    } else {
      risk_.verify_positions(s, now_);
      if (r.mismatch_confirmed) risk_.kill(KillReason::PositionMismatch, now_);
    }
    service_risk(now_);
  }

  void on_gateway_state(bool connected, Nanos now) override {
    now_ = std::max(now_, now);
    gateway_up_ = connected;
    risk_.on_connectivity(feed_up_, gateway_up_, now_);
    exec_.on_gateway_state(connected, now_);
    obs_.on_alert(connected ? "order entry connected" : "order entry disconnected", now_);
    service_risk(now_);
  }
  // The market data link as a whole (live drivers). Individual holes arrive as Disconnect messages.
  void on_feed_state(bool connected, Nanos now) {
    now_ = std::max(now_, now);
    if (feed_up_ == connected) return;
    feed_up_ = connected;
    risk_.on_connectivity(feed_up_, gateway_up_, now_);
    obs_.on_alert(connected ? "market data connected" : "market data disconnected", now_);
    service_risk(now_);
  }

  void on_funding(InstrId i, double rate, Nanos now) override {
    now_ = std::max(now_, now);
    if (i >= cfg_.n_traded || ledger_.position(i) == 0) return;
    const double mark = marks_[i];
    if (journal_) journal_->append_funding(i, rate, mark, now_);
    risk_.on_funding(i, ledger_.notional(i, mark) * rate);
    ledger_.on_funding(i, rate, mark);
    service_risk(now_);
  }

  // ------------------------------------------------------------------------------ housekeeping

  void on_timer(Nanos now) override {
    now_ = std::max(now_, now);
    if (!link_reported_) {  // the gateway may have been up before we existed
      link_reported_ = true;
      gateway_up_ = timed_gw_.connected();
      risk_.on_connectivity(feed_up_, gateway_up_, now_);
    }
    risk_.on_timer(now_);
    for (std::size_t i = 0; i < cfg_.n_traded; ++i)
      if (inst_[i]->last_book && now_ - inst_[i]->last_book > cfg_.max_data_age) withdraw(static_cast<InstrId>(i));
    exec_.on_timer(now_);
    settle_markouts();
    if (now_ >= next_account_poll_ && (!account_pending_ || now_ >= next_account_poll_ + cfg_.account_poll) && timed_gw_.request_account(now_)) {
      account_pending_ = true;
      // Until armed, ask often: nothing trades before the first reconciliation.
      next_account_poll_ = now_ + (risk_.state() == RiskState::Disarmed ? kSecond : cfg_.account_poll);
    }
    service_risk(now_);
    if (risk_.flatten_allowed()) flatten();
    if (next_equity_ == 0) next_equity_ = (now_ / cfg_.equity_interval + 1) * cfg_.equity_interval;
    if (now_ >= next_equity_) {
      publish_equity(next_equity_);
      next_equity_ = (now_ / cfg_.equity_interval + 1) * cfg_.equity_interval;
    }
  }

  // Operator or supervisor action.
  void kill(KillReason why, Nanos now) {
    now_ = std::max(now_, now);
    risk_.kill(why, now_);
    service_risk(now_);
  }
  // Time from receiving the triggering message to handing its order to the gateway; drives the
  // latency breaker. Only meaningful when real time passes, so backtests never call it.
  void report_tick_to_order(Nanos latency, Nanos now) { risk_.on_tick_to_order(latency, now); }

  // ------------------------------------------------------------------------------ views

  const EngineConfig& config() const { return cfg_; }
  const L2Book& book(InstrId i) const { return inst_.at(i)->book; }
  const RegimeDetector& regime(InstrId i) const { return inst_.at(i)->regime; }
  Nanos last_book_ns(InstrId i) const { return inst_.at(i)->last_book; }
  const OrderManager& orders() const { return oms_; }
  const Ledger& ledger() const { return ledger_; }
  const RiskEngine& risk() const { return risk_; }
  RiskEngine& risk() { return risk_; }
  const ExecutionEngine& execution() const { return exec_; }
  const StrategyAllocator& allocator() const { return alloc_; }
  const FeedStats& feed() const { return feed_; }
  const LatencyHistogram& ack_latency() const { return ack_latency_; }
  std::span<const double> marks() const { return marks_; }
  std::uint64_t venue_rejects(VenueReason r) const { return venue_rejects_[static_cast<std::size_t>(r)]; }
  std::uint64_t decisions() const { return decisions_; }
  double equity() const { return cfg_.capital + ledger_.portfolio_pnl(marks_).net(); }

 private:
  static constexpr std::size_t kHistory = 1024, kMarkouts = 4096;  // powers of two

  struct Snapshot { Nanos local_ns = 0; FeatureVector f; };
  struct Instrument {
    explicit Instrument(const RegimeConfig& r) : regime(r) {}
    L2Book book;
    std::unique_ptr<FeatureEngine> features;  // traded instruments only
    RegimeDetector regime;
    Nanos last_book = 0;
    std::vector<Snapshot> history;
    std::uint64_t n_history = 0;
  };
  struct Markout { InstrId instr; StrategyId strategy; Side side; double px; double fee_bps; Nanos due; };

  // Decorators that attribute time to the risk check and to order hand-off without teaching either
  // the execution engine or the risk engine about measurement.
  struct TimedRisk final : IRiskGate {
    RiskEngine& r; Engine& e;
    TimedRisk(RiskEngine& risk, Engine& engine) : r(risk), e(engine) {}
    RiskReject check_and_reserve(const OrderRequest& o, Nanos now) override {
      if (!e.timing_) return r.check_and_reserve(o, now);
      const auto t = tsc_now();
      const RiskReject v = r.check_and_reserve(o, now);
      e.lat_[Stage::Risk] += tsc_now() - t;
      return v;
    }
    void release(OrderId id) override { r.release(id); }
  };
  struct TimedGateway final : IOrderGateway {
    IOrderGateway& g; Engine& e;
    TimedGateway(IOrderGateway& gateway, Engine& engine) : g(gateway), e(engine) {}
    template <class Fn> bool timed(Fn&& fn) {
      if (!e.timing_) return fn();
      const auto t = tsc_now();
      const bool ok = fn();
      e.lat_[Stage::Submit] += tsc_now() - t;
      return ok;
    }
    bool send(const OrderRequest& o, Nanos now) override { return timed([&] { return g.send(o, now); }); }
    bool cancel(OrderId id, InstrId i, Nanos now) override { return timed([&] { return g.cancel(id, i, now); }); }
    bool cancel_all(Nanos now) override { return g.cancel_all(now); }
    bool request_account(Nanos now) override { return g.request_account(now); }
    bool connected() const override { return g.connected(); }
  };

  void lap(Stage s) {
    if (!timing_) return;
    const auto t = tsc_now();
    lat_[s] += t - stamp_;
    stamp_ = t;
  }

  void decide(InstrId i, Nanos now) {
    Instrument& in = *inst_[i];
    if (!in.book.valid() || now - in.last_book > cfg_.max_data_age) return;  // withdrawn already
    const FeatureVector& f = in.features->snapshot(exch_now_);
    if (!in.history.empty()) in.history[in.n_history++ & (kHistory - 1)] = {now, f};
    lap(Stage::Features);
    Intent desired;
    const RegimeState& regime = in.regime.update(f);
    if (f.valid) risk_.on_volatility(i, f[F::VolFastBps]);
    if (f.valid && risk_.state() != RiskState::Disarmed && risk_.state() != RiskState::Halted) {
      const InstrumentSpec& spec = cfg_.specs[i];
      const auto limit = static_cast<Lots>(cfg_.max_position_notional / spec.notional(marks_[i], 1));
      const StrategyContext x{i, now, spec, in.book, f, regime, cfg_.fees[i], ledger_.position(i), limit};
      for (std::size_t s = 0; s < strategies_.size(); ++s) {
        intents_[s] = {};
        strategies_[s]->evaluate(x, intents_[s]);
      }
      alloc_.combine(intents_, x, desired);
      ++decisions_;
    }
    if (!timing_) { exec_.reconcile(i, desired, in.book, now, now); return; }
    lap(Stage::Decide);
    const std::uint64_t inner = lat_[Stage::Risk] + lat_[Stage::Submit];
    exec_.reconcile(i, desired, in.book, now, now);
    // The order diff itself belongs to the decision; risk and submission are timed on their own.
    const auto t = tsc_now();
    lat_[Stage::Decide] += (t - stamp_) - (lat_[Stage::Risk] + lat_[Stage::Submit] - inner);
    stamp_ = t;
  }

  void withdraw(InstrId i) { exec_.reconcile(i, Intent{}, inst_[i]->book, now_, now_); }

  // Closes what is left after a halt, if the operator has configured that. Runs from the timer, through the
  // same execution, risk, journal and gateway path as any other order: reduce-only IOC slices at most
  // max_slippage_bps beyond the touch. It starts only when the cancel sweep is complete, because an order
  // that is still working could change the position under us.
  void flatten() {
    if (exec_.draining()) return;
    const RiskLimits& lim = risk_.limits();
    for (std::size_t k = 0; k < cfg_.n_traded; ++k) {
      const auto i = static_cast<InstrId>(k);
      const Lots pos = ledger_.position(i);
      const L2Book& book = inst_[k]->book;
      if (pos == 0 || !book.valid() || now_ - inst_[k]->last_book > cfg_.max_data_age) continue;
      const Side side = pos > 0 ? Side::Sell : Side::Buy;
      // Charge the closing trade to the strategy that holds most of the position.
      StrategyId owner = 0;
      Lots held = 0;
      for (std::size_t s = 0; s < strategies_.size(); ++s) {
        const Lots own = ledger_.strategy_position(static_cast<StrategyId>(s), i) * (pos > 0 ? 1 : -1);
        if (own > held) { held = own; owner = static_cast<StrategyId>(s); }
      }
      const double mid = book.mid();
      const auto slip = static_cast<Ticks>(std::floor(std::min(lim.max_slippage_bps, lim.price_band_bps) * 1e-4 * mid));
      Intent out;
      QuoteIntent& q = out[side];
      q.px = side == Side::Sell ? book.side(Side::Buy).best().px - slip : book.side(Side::Sell).best().px + slip;
      const double lot_value = cfg_.specs[k].notional(std::max(static_cast<double>(q.px), mid), 1);
      q.qty = std::min<Lots>(std::abs(pos), static_cast<Lots>(std::floor(lim.max_order_notional / lot_value)));
      q.tif = Tif::Ioc;
      q.reduce_only = true;
      q.strategy = owner;
      exec_.reconcile(i, out, book, now_, now_);
    }
  }

  // Acts on whatever the risk engine has decided since the last event.
  void service_risk(Nanos now) {
    for (std::size_t i = 0; i < cfg_.n_traded; ++i)
      if (risk_.cancel_required(static_cast<InstrId>(i))) withdraw(static_cast<InstrId>(i));
    if (cfg_.leader >= 0) risk_.cancel_required(static_cast<InstrId>(cfg_.leader));  // no orders there
    if (risk_.cancel_all_required()) exec_.cancel_all(now);
    if (risk_.state() != last_risk_state_) {
      last_risk_state_ = risk_.state();
      obs_.on_alert(std::string("risk state: ") + to_string(last_risk_state_) +
                    (last_risk_state_ == RiskState::Halted ? std::string(" (") + to_string(risk_.kill_reason()) + ")" : ""), now);
    }
  }

  // Positions that existed before this process: valued at the current mid, attributed to nobody.
  bool adopt_start_position(const AccountSnapshot& s) {
    for (std::size_t i = 0; i < cfg_.specs.size(); ++i)
      if (s.position[i] != oms_.position(static_cast<InstrId>(i)) && !inst_[i]->book.valid()) return false;
    for (std::size_t i = 0; i < cfg_.specs.size(); ++i) {
      const auto id = static_cast<InstrId>(i);
      const Lots diff = s.position[i] - oms_.position(id);
      if (diff == 0) continue;
      const auto px = static_cast<Ticks>(std::lround(inst_[i]->book.mid()));
      if (journal_) journal_->append_adjust(id, kUnattributed, diff, px, now_);
      ledger_.adjust(id, kUnattributed, diff, px);
      oms_.set_position(id, s.position[i]);
      obs_.on_alert("inherited position in " + cfg_.specs[i].symbol + ": " + std::to_string(s.position[i]) + " lots", now_);
    }
    return true;
  }

  void schedule_markout(const ExecReport& r, const ApplyResult& a, InstrId i) {
    if (a.order->req.strategy >= strategies_.size()) return;
    if (markout_tail_ - markout_head_ == kMarkouts) ++markout_head_;  // overload: drop the oldest judgement
    const double notional = cfg_.specs[i].notional(r.last_px, a.fill_qty);
    markouts_[markout_tail_++ & (kMarkouts - 1)] = {i, a.order->req.strategy, r.side, static_cast<double>(r.last_px), r.fee / notional * 1e4, now_ + cfg_.markout_horizon};
  }
  void settle_markouts() {
    for (; markout_head_ != markout_tail_; ++markout_head_) {
      const Markout& m = markouts_[markout_head_ & (kMarkouts - 1)];
      if (m.due > now_) return;
      alloc_.on_fill_markout(m.strategy, sign(m.side) * (marks_[m.instr] - m.px) / m.px * 1e4 - m.fee_bps);
    }
  }

  const FeatureVector* features_before(const Instrument& in, Nanos local) const {
    if (in.history.empty() || in.n_history == 0) return nullptr;
    const std::uint64_t n = std::min<std::uint64_t>(in.n_history, kHistory);
    for (std::uint64_t k = 1; k <= n; ++k) {
      const Snapshot& s = in.history[(in.n_history - k) & (kHistory - 1)];
      if (s.local_ns <= local) return &s.f;
    }
    return nullptr;
  }

  void publish_equity(Nanos ts) {
    const Pnl p = ledger_.portfolio_pnl(marks_);
    for (std::size_t s = 0; s < strategies_.size(); ++s) strategy_pnl_[s] = ledger_.strategy_pnl(static_cast<StrategyId>(s), marks_).net();
    obs_.on_equity({ts, p, cfg_.capital + p.net(), risk_.gross_exposure(), risk_.net_exposure(), risk_.drawdown(), oms_.open_count(), strategy_pnl_});
  }

  void fail(const char* what) {
    obs_.on_alert(what, now_);
    risk_.kill(KillReason::InternalError, now_);
  }

  EngineConfig cfg_;
  IEngineObserver& obs_;
  bool timing_ = false;
  LatencySample lat_{};
  std::uint64_t stamp_ = 0;
  TimedGateway timed_gw_;
  OrderManager oms_;
  Ledger ledger_;
  RiskEngine risk_;
  TimedRisk timed_risk_;
  ExecutionEngine exec_;
  StrategyAllocator alloc_;
  JournalWriter* journal_ = nullptr;

  std::vector<std::unique_ptr<Instrument>> inst_;
  std::vector<std::unique_ptr<IStrategy>> strategies_;
  std::vector<Intent> intents_;
  std::vector<double> marks_;  // last valid mid in ticks, NaN before the first
  std::vector<double> strategy_pnl_;
  std::vector<Markout> markouts_;
  std::uint64_t markout_head_ = 0, markout_tail_ = 0;

  Nanos now_ = 0, exch_now_ = 0;
  Nanos next_equity_ = 0, next_account_poll_ = 0;
  bool account_pending_ = false, first_account_seen_ = false;
  bool feed_up_ = true, gateway_up_ = true, link_reported_ = false;
  RiskState last_risk_state_ = RiskState::Disarmed;
  FeedStats feed_;
  LatencyHistogram ack_latency_;
  std::array<std::uint64_t, 8> venue_rejects_{};
  std::uint64_t decisions_ = 0;
};

}  // namespace hft
