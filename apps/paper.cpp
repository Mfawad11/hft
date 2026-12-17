// Paper trading: the production engine on live public market data, against the simulated venue.
//
// usage: paper --config configs/paper.ini --run-dir runs/<id> [--duration-s N] [--set section.key=value]...
//
// This program cannot place real orders: it contains no order-entry code and refuses to start unless
// mode.trading = paper.
//
// Threads: the feed thread (socket, decode, ring), the engine thread (this one), and the publisher
// (files, state.json, KILL file). The engine thread never touches a file or a socket, except the
// journal, which is a memory copy.
//
// To stop: SIGINT or SIGTERM (orders are cancelled first), or create <run-dir>/KILL (kill switch; the
// process keeps running, halted, so that its state can be inspected).
#include <pthread.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <iostream>
#include <thread>

#include "hft/core/async_log.hpp"
#include "hft/engine/engine.hpp"
#include "hft/engine/run_info.hpp"
#include "hft/engine/state.hpp"
#include "hft/net/bybit_public_feed.hpp"
#include "hft/net/bybit_rest.hpp"

using namespace hft;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop.store(true); }

struct EquityRecord { EquitySample s; std::array<double, kMaxStrategies> strategy_pnl; };

struct Channels {  // engine thread -> publisher thread
  SpscRing<FillRecord> fills{1 << 12};
  SpscRing<EquityRecord> equity{1 << 8};
  SpscRing<LatencySample> latency{1 << 14};
  SpscRing<StateSnapshot> state{1 << 2};
  std::atomic<std::uint64_t> lost{0};

  template <class T>
  void push(SpscRing<T>& r, const T& v) {
    if (T* slot = r.try_claim()) { *slot = v; r.publish(); }
    else lost.fetch_add(1, std::memory_order_relaxed);
  }
};

class PaperObserver final : public IEngineObserver {
 public:
  PaperObserver(Channels& ch, AsyncLog& log) : ch_(ch), log_(log) {}
  void on_fill(const EngineFill& f) override {
    const ExecReport& r = f.report;
    ch_.push(ch_.fills, FillRecord{r.recv_ns, r.exch_ns, r.instr, f.strategy, r.side, r.maker, f.spec.price(r.last_px), f.spec.qty(r.last_qty), r.fee, f.mid, f.spec.qty(f.position_after), r.id, r.exec_id});
    log_.info(r.recv_ns, "fill", {{"symbol", f.spec.symbol}, {"side", to_string(r.side)}, {"px", f.spec.price(r.last_px)}, {"qty", f.spec.qty(r.last_qty)}, {"maker", r.maker}, {"order_id", r.id}});
  }
  void on_equity(const EquitySample& s) override {
    EquityRecord e{s, {}};
    std::copy(s.strategy_pnl.begin(), s.strategy_pnl.end(), e.strategy_pnl.begin());
    ch_.push(ch_.equity, e);
  }
  void on_alert(std::string_view what, Nanos now) override { log_.warn(now, "alert", {{"what", what}}); }

 private:
  Channels& ch_;
  AsyncLog& log_;
};

void pin(std::int64_t cpu) {
  if (cpu < 0) return;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(static_cast<std::size_t>(cpu), &set);
  if (::pthread_setaffinity_np(::pthread_self(), sizeof set, &set) != 0) throw std::runtime_error("cannot pin to cpu " + std::to_string(cpu));
}

}  // namespace

int main(int argc, char** argv) try {
  std::string config_path, run_dir;
  double duration_s = 0;
  std::vector<std::pair<std::string, std::string>> overrides;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&] { if (++i >= argc) throw std::runtime_error(a + " needs a value"); return std::string(argv[i]); };
    if (a == "--config") config_path = value();
    else if (a == "--run-dir") run_dir = value();
    else if (a == "--duration-s") duration_s = std::stod(value());
    else if (a == "--set") {
      const std::string kv = value();
      const auto eq = kv.find('=');
      if (eq == std::string::npos) throw std::runtime_error("--set expects section.key=value");
      overrides.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    } else throw std::runtime_error("unknown option " + a);
  }
  if (config_path.empty() || run_dir.empty()) {
    std::cerr << "usage: paper --config FILE --run-dir DIR [--duration-s N] [--set section.key=value]...\n";
    return 2;
  }
  Config c = Config::load(config_path);
  for (const auto& [k, v] : overrides) c.set(k, v);
  if (c.str("mode.trading") != "paper") throw std::runtime_error("mode.trading must be 'paper': this program has no other mode");

  const EngineConfig ec = EngineConfig::from_config(c);
  const SimConfig sc = SimConfig::from_config(c);
  const ReplayConfig rc = ReplayConfig::from_config(c);
  const auto fc = net::PublicFeedConfig::from(c);
  const bool spin = c.flag("paper.spin", false);
  const std::int64_t cpu = c.integer("paper.cpu", -1);
  const auto state_every = static_cast<Nanos>(c.num("paper.state_interval_ms", 500) * 1e6);

  // Venue metadata is checked, not assumed: a changed tick size would corrupt every price.
  net::BybitRest rest(c.str("feed.rest_url", "https://api.bybit.com"));
  for (const auto& spec : ec.specs) {
    const InstrumentSpec v = rest.instrument(spec.symbol);
    if (std::abs(v.tick_size - spec.tick_size) > 1e-12 || std::abs(v.lot_size - spec.lot_size) > 1e-12)
      throw std::runtime_error("tick or lot size of " + spec.symbol + " differs from the venue's current values");
  }
  const net::ClockOffset offset = rest.measure_clock_offset(20, 50);
  const Nanos to_venue = offset.offset_ns();
  std::fprintf(stderr, "clock offset %.1f ms (+/- %.1f ms)\n", static_cast<double>(to_venue) * 1e-6, static_cast<double>(offset.error_bound_ns()) * 1e-6);

  RunRecorder rec(run_dir, ec.strategies);
  AsyncLog log(run_dir + "/events.jsonl");
  Channels ch;
  PaperObserver obs(ch, log);
  SimExchange sim(sc, ec.specs);
  const Nanos started = wall_now() + to_venue;
  // Ids embed the start second, so they stay unique and increasing across restarts.
  Engine engine(c, sim, obs, static_cast<OrderId>(started / kSecond) << 24 | 1);
  JournalWriter journal(run_dir + "/journal.bin", JournalOptions::from_config(c));
  engine.attach_journal(&journal);
  engine.enable_timing(true);
  engine.on_feed_state(false, started);
  SpscRing<MdMsg> ring(1 << 10);
  net::BybitPublicFeed feed(fc, ec.specs, ring);
  ReplayDriver driver(rc, sim, engine);
  c.check_all_used();
  rec.config(to_ini(c));

  RunMeta meta;
  meta.run_id = std::filesystem::path(run_dir).filename();
  meta.mode = "paper";
  meta.config_hash = c.hash();
  for (std::size_t i = 0; i < ec.specs.size(); ++i) { meta.symbols.push_back(ec.specs[i].symbol); meta.fees[ec.specs[i].symbol] = ec.fees[i]; }
  meta.start_ns = started;
  meta.seed = sc.seed;
  meta.latency = {{"order", sc.order_latency}, {"ack", sc.ack_latency}};
  meta.data_files = {fc.url};
  rec.meta(meta);

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  std::atomic<bool> kill_requested{false};

  StageHistograms stages;  // owned by the publisher until it has been joined
  std::jthread publisher([&](const std::stop_token& st) {
    std::deque<FillRecord> recent;
    bool last_round = false;
    while (true) {
      last_round = st.stop_requested();
      while (const FillRecord* f = ch.fills.front()) {
        rec.fill({f->recv_ns, f->exch_ns, ec.specs[f->instr].symbol, f->side, f->px, f->qty, f->px * f->qty, f->fee, f->maker,
                  f->strategy < ec.strategies.size() ? std::string_view(ec.strategies[f->strategy]) : "none", f->order_id, f->exec_id, f->mid, f->position_after});
        recent.push_front(*f);
        if (recent.size() > 50) recent.pop_back();
        ch.fills.pop();
      }
      while (const EquityRecord* e = ch.equity.front()) {
        const EquitySample& s = e->s;
        rec.equity({s.ts_ns, s.equity, s.pnl.realized, s.pnl.unrealized, s.pnl.fees, s.pnl.funding, s.gross_exposure, s.net_exposure, s.drawdown, s.open_orders, {e->strategy_pnl.data(), ec.strategies.size()}});
        ch.equity.pop();
      }
      while (const LatencySample* l = ch.latency.front()) { stages.add(*l); ch.latency.pop(); }
      const StateSnapshot* snap = nullptr;
      while (const StateSnapshot* s = ch.state.front()) {
        if (ch.state.size_approx() > 1) { ch.state.pop(); continue; }
        snap = s;
        break;
      }
      if (snap) {
        std::map<std::string, LatencyHistogram> lat;
        for (std::size_t i = 0; i < kNumStages; ++i) if (stages.h[i].count()) lat[kStageNames[i]] = stages.h[i];
        if (const auto p = feed.parse_latency(); p.count()) lat["parse"] = p;
        const net::FeedStats fs = feed.stats();
        sim::write_file_atomic(run_dir + "/state.json",
                               state_json(*snap, ec, "paper", meta.run_id, started, meta.config_hash, recent, lat, {fs.connected, fs.reconnects, fs.gaps, fs.messages, static_cast<double>(to_venue) * 1e-6}));
        ch.state.pop();
      }
      rec.flush();
      if (std::filesystem::exists(run_dir + "/KILL")) kill_requested.store(true);
      if (last_round) return;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });

  pin(cpu);
  feed.start();
  const double k = TscScale::ns_per_tick();
  Nanos next_state = 0, next_link_check = 0, stop_at = duration_s > 0 ? started + static_cast<Nanos>(duration_s * 1e9) : sim::kNever;
  Nanos drain_until = 0;
  bool killed = false;
  while (true) {
    if (const MdMsg* m = ring.front()) {
      const Nanos popped = wall_now();
      driver.step_live(*m, popped + to_venue);
      const Nanos done = wall_now();
      LatencySample& s = engine.sample();
      s.to_ns(k);
      s[Stage::Feed] = static_cast<std::uint64_t>(std::max<Nanos>(1, m->h.pub_ns + to_venue - m->h.exch_ns));
      s[Stage::Queue] = static_cast<std::uint64_t>(std::max<Nanos>(1, popped - m->h.pub_ns));
      if (s[Stage::Submit]) {
        s[Stage::TickToOrder] = static_cast<std::uint64_t>(std::max<Nanos>(1, done - m->h.pub_ns));
        engine.report_tick_to_order(done - m->h.pub_ns, done + to_venue);
      }
      if (m->h.type == MsgType::Disconnect) s = {};
      ch.push(ch.latency, s);
      ring.pop();
    } else {
      driver.poll_live(wall_now() + to_venue);
      if (!spin) std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    const Nanos now = wall_now() + to_venue;
    if (now >= next_link_check) {
      next_link_check = now + 100 * kMilli;
      engine.on_feed_state(feed.stats().synced, now);
      if (kill_requested.load(std::memory_order_relaxed) && !killed) { killed = true; engine.kill(KillReason::Manual, now); }
    }
    if (now >= next_state) {
      next_state = now + state_every;
      if (StateSnapshot* s = ch.state.try_claim()) { StateSnapshot::fill(*s, engine, now); ch.state.publish(); }
    }
    if (!drain_until && (g_stop.load(std::memory_order_relaxed) || now >= stop_at)) {
      log.info(now, "shutdown requested", {{"open_orders", engine.orders().open_count()}});
      engine.kill(KillReason::Manual, now);  // cancels everything and blocks new orders
      drain_until = now + 5 * kSecond;
    }
    if (drain_until && (engine.orders().open_count() == 0 || now >= drain_until)) break;
  }
  const Nanos ended = wall_now() + to_venue;
  feed.stop();
  publisher.request_stop();
  publisher.join();

  meta.end_ns = ended;
  rec.meta(meta);
  RunSummary sum = summarise(engine);
  const net::FeedStats fs = feed.stats();
  sum.feed_faults["feed_gaps"] = fs.gaps;
  sum.feed_faults["feed_reconnects"] = fs.reconnects;
  sum.feed_faults["parse_errors"] = fs.parse_errors;
  sum.extra["feed_messages"] = static_cast<double>(fs.messages);
  sum.extra["feed_fast_path"] = static_cast<double>(fs.fast_path);
  sum.extra["clock_offset_ms"] = static_cast<double>(to_venue) * 1e-6;
  sum.extra["clock_offset_error_ms"] = static_cast<double>(offset.error_bound_ns()) * 1e-6;
  sum.extra["records_lost"] = static_cast<double>(ch.lost.load());
  rec.summary(sum);
  std::map<std::string, LatencyHistogram> lat;
  for (std::size_t i = 0; i < kNumStages; ++i) if (stages.h[i].count()) lat[kStageNames[i]] = stages.h[i];
  lat["parse"] = feed.parse_latency();
  lat["order_ack"] = engine.ack_latency();
  rec.latency(lat);
  rec.flush();

  const Pnl p = engine.ledger().portfolio_pnl(engine.marks());
  std::printf("{\"run\":\"%s\",\"net\":%.4f,\"fees\":%.4f,\"fills\":%lu,\"turnover\":%.0f,\"messages\":%lu,\"gaps\":%lu,\"reconnects\":%lu,\"open_orders_left\":%zu}\n", run_dir.c_str(), p.net(), p.fees,
              engine.ledger().portfolio_fills(), turnover(engine), fs.messages, fs.gaps, fs.reconnects, engine.orders().open_count());
  return engine.orders().open_count() == 0 ? 0 : 3;
} catch (const std::exception& e) {
  std::cerr << "paper: " << e.what() << "\n";
  return 1;
}
