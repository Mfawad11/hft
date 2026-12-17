// The whole engine against the simulated venue: determinism, kill switch, faults and crash recovery.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <unistd.h>

#include <filesystem>

#include "hft/engine/engine.hpp"
#include "hft/sim/replay.hpp"
#include "hft/sim/synthetic.hpp"

using namespace hft;
namespace fs = std::filesystem;

namespace {

constexpr Nanos kT0 = 1'797'206'400 * kSecond;  // 2026-12-14 00:00 UTC

struct Dir {
  fs::path path;
  Dir() {
    std::string t = (fs::temp_directory_path() / "hft_engine_XXXXXX").string();
    REQUIRE(::mkdtemp(t.data()) != nullptr);
    path = t;
  }
  ~Dir() { std::error_code ec; fs::remove_all(path, ec); }
  std::string operator/(const std::string& f) const { return (path / f).string(); }
};

Config config() {
  Config c = Config::load(std::string(HFT_SOURCE_DIR) + "/configs/backtest.ini");
  c.set("features.warmup_s", "30");
  c.set("features.rewarm_s", "10");
  c.set("replay.book_latency_us", "5000");
  c.set("replay.trade_latency_us", "5000");
  c.set("sim.order_latency_us", "5000");
  c.set("sim.ack_latency_us", "5000");
  return c;
}

const std::vector<SymbolSource>& market(const Dir& d, bool leader_quotes = false, Nanos length = 300 * kSecond) {
  static std::vector<SymbolSource> src;
  src.clear();
  const EngineConfig ec = EngineConfig::from_config(config());
  sim::SyntheticConfig s;
  s.start_ns = kT0;
  s.duration = length;
  s.leader_quotes = leader_quotes;
  std::vector<std::string> paths;
  for (const auto& spec : ec.specs) paths.push_back(d / (spec.symbol + (leader_quotes ? "_q.evt" : ".evt")));
  const std::vector<double> px = {0.12, 0.09, 45'000.0};
  sim::write_synthetic(s, ec.specs, px, ec.leader, paths);
  for (const auto& p : paths) src.push_back({{p}, ""});
  return src;
}

struct Log final : IEngineObserver {
  std::vector<std::string> fills, alerts;
  void on_fill(const EngineFill& f) override {
    const ExecReport& r = f.report;
    fills.push_back(std::to_string(r.recv_ns) + "/" + std::to_string(r.id) + "/" + std::to_string(r.last_px) + "/" + std::to_string(r.last_qty) + (r.maker ? "m" : "t"));
  }
  void on_alert(std::string_view what, Nanos) override { alerts.emplace_back(what); }
  bool alerted(const std::string& part) const {
    return std::any_of(alerts.begin(), alerts.end(), [&](const std::string& a) { return a.find(part) != std::string::npos; });
  }
};

// Stands between driver and engine so that a test can intervene at a chosen time.
struct Harness final : ITradingEngine {
  Config cfg;
  SimExchange sim;
  Log log;
  std::unique_ptr<JournalWriter> journal;
  std::unique_ptr<Engine> engine;
  Nanos act_at = 0;
  std::function<void(Harness&, Nanos)> act;
  std::function<bool(const MdMsg&, Nanos)> drop_md;
  std::function<void(AccountSnapshot&)> tamper;

  explicit Harness(const Config& c) : cfg(c), sim(SimConfig::from_config(c), EngineConfig::from_config(c).specs) {
    engine = std::make_unique<Engine>(cfg, sim, log);
  }
  ReplayStats run(const std::vector<SymbolSource>& src) { return ReplayDriver(ReplayConfig::from_config(cfg), sim, *this).run(src); }

  void on_md(const MdMsg& m, Nanos now) override { if (!drop_md || !drop_md(m, now)) engine->on_md(m, now); }
  void on_exec(const ExecReport& r) override { engine->on_exec(r); }
  void on_account(const AccountSnapshot& s) override {
    if (!tamper) return engine->on_account(s);
    auto copy = std::make_unique<AccountSnapshot>(s);
    tamper(*copy);
    engine->on_account(*copy);
  }
  void on_gateway_state(bool up, Nanos now) override { engine->on_gateway_state(up, now); }
  void on_funding(InstrId i, double r, Nanos now) override { engine->on_funding(i, r, now); }
  void on_timer(Nanos now) override {
    if (act && now >= act_at) { auto f = std::move(act); act = nullptr; f(*this, now); }
    engine->on_timer(now);
  }
  bool agrees() const {
    for (InstrId i = 0; i < 2; ++i)
      if (engine->ledger().position(i) != sim.venue_position(i) || engine->orders().position(i) != sim.venue_position(i)) return false;
    return true;
  }
  bool flat() const { return sim.venue_position(0) == 0 && sim.venue_position(1) == 0; }
  bool holding() const { return sim.venue_position(0) != 0 || sim.venue_position(1) != 0; }
};

}  // namespace

TEST_CASE("the same inputs give the same run, to the last fill") {
  Dir d;
  const auto& src = market(d);
  Harness a(config()), b(config());
  a.run(src);
  b.run(src);
  REQUIRE(a.log.fills.size() > 20);
  CHECK(a.log.fills == b.log.fills);
  CHECK(a.engine->equity() == b.engine->equity());
  CHECK(a.agrees());
  CHECK(a.engine->risk().state() == RiskState::Normal);
  Config other = config();
  other.set("sim.seed", "2");
  other.set("sim.order_jitter_us", "20000");
  Harness c(other);
  c.run(src);
  CHECK(c.log.fills != a.log.fills);
}

TEST_CASE("leader quotes change nothing unless they are asked for") {
  Dir d1, d2;
  Harness trades_only(config()), ignored(config());
  trades_only.run(market(d1));
  const auto& with_quotes = market(d2, true);
  ignored.run(with_quotes);
  REQUIRE(trades_only.log.fills.size() > 20);
  CHECK(ignored.engine->feed().books > trades_only.engine->feed().books);
  CHECK(ignored.log.fills == trades_only.log.fills);
  Config c = config();
  c.set("engine.leader_quotes", "true");
  Harness used(c);
  used.run(with_quotes);
  CHECK(used.agrees());
}

TEST_CASE("kill switch: cancels, then holds the position or closes it, as configured") {
  Dir d;
  const auto& src = market(d);
  for (const bool flatten : {false, true}) {
    CAPTURE(flatten);
    Config c = config();
    c.set("risk.flatten_on_halt", flatten ? "true" : "false");
    Harness h(c);
    bool was_holding = false;
    std::uint64_t passive_before = 0;
    // Waits for a position, then pulls the switch.
    std::function<void(Harness&, Nanos)> pull = [&](Harness& x, Nanos now) {
      if (!x.holding()) { x.act = pull; return; }
      was_holding = true;
      x.engine->kill(KillReason::Manual, now);
      passive_before = x.engine->execution().counters().orders_sent - x.engine->execution().counters().aggressive_sent;
    };
    h.act_at = kT0 + 60 * kSecond;
    h.act = pull;
    h.run(src);
    REQUIRE(was_holding);
    CHECK(h.engine->risk().state() == RiskState::Halted);
    CHECK(h.engine->risk().kill_reason() == KillReason::Manual);
    CHECK(h.sim.venue_open_orders() == 0);
    CHECK(h.agrees());
    const auto& n = h.engine->execution().counters();
    CHECK(n.orders_sent - n.aggressive_sent == passive_before);  // nothing passive after the halt
    CHECK(h.flat() == flatten);
    CHECK((n.aggressive_sent > 0) == flatten);
  }
}

TEST_CASE("a position the venue does not confirm halts trading and is never flattened") {
  Dir d;
  Config c = config();
  c.set("risk.flatten_on_halt", "true");
  Harness h(c);
  h.act_at = kT0 + 60 * kSecond;
  h.act = [](Harness& x, Nanos) { x.tamper = [](AccountSnapshot& s) { s.position[0] += 5000; }; };
  h.run(market(d));
  CHECK(h.engine->risk().state() == RiskState::Halted);
  CHECK(h.engine->risk().kill_reason() == KillReason::PositionMismatch);
  CHECK(h.sim.venue_open_orders() == 0);
  CHECK(h.engine->execution().counters().aggressive_sent == 0);
}

TEST_CASE("silent market data withdraws the quotes") {
  Dir d;
  Harness h(config());
  std::size_t open_during = 99;
  h.drop_md = [](const MdMsg&, Nanos now) { return now > kT0 + 100 * kSecond && now < kT0 + 110 * kSecond; };
  h.act_at = kT0 + 105 * kSecond;
  h.act = [&](Harness& x, Nanos) { open_during = x.sim.venue_open_orders(); };
  h.run(market(d));
  CHECK(open_during == 0);
  CHECK(h.agrees());
  CHECK(h.engine->risk().state() != RiskState::Halted);
  CHECK(std::stoll(h.log.fills.back()) > kT0 + 110 * kSecond);  // and quoting resumed
}

TEST_CASE("lost, duplicated and refused reports, and a broken order link, leave the books right") {
  Dir d;
  const auto& src = market(d, false, 600 * kSecond);
  for (std::uint64_t seed = 1; seed <= 5; ++seed) {
    CAPTURE(seed);
    Config c = config();
    c.set("sim.seed", std::to_string(seed));
    c.set("sim.fault.duplicate_report_prob", "0.1");
    c.set("sim.fault.reject_prob", "0.05");
    c.set("sim.fault.disconnect_windows", std::to_string(kT0 + 150 * kSecond) + ":" + std::to_string(kT0 + 165 * kSecond));
    c.set("engine.account_poll_s", "5");
    c.set("replay.drain_ms", "20000");
    Harness h(c);
    h.run(src);
    CHECK(h.sim.stats().reports_duplicated > 0);
    CHECK(h.sim.stats().rejects > 0);
    CHECK(h.log.alerted("order entry disconnected"));
    CHECK(h.agrees());
    CHECK(h.engine->risk().state() == RiskState::Normal);
    CHECK(h.log.fills.size() > 20);
  }
}

TEST_CASE("crash recovery continues from the journal with the right position") {
  Dir d;
  Harness h(config());
  const std::string path = d / "orders.journal";
  h.journal = std::make_unique<JournalWriter>(path, JournalOptions{});
  h.engine->attach_journal(h.journal.get());
  std::array<Lots, 2> at_crash{};
  double pnl_at_crash = 0, pnl_recovered = -1;
  RecoveryReport rep;
  RiskState after = RiskState::Normal;
  std::function<void(Harness&, Nanos)> crash = [&](Harness& x, Nanos) {
    if (!x.holding() || !x.agrees()) { x.act = crash; return; }
    at_crash = {x.engine->ledger().position(0), x.engine->ledger().position(1)};
    const std::vector<double> marks(x.engine->marks().begin(), x.engine->marks().end());
    pnl_at_crash = x.engine->ledger().portfolio_pnl(marks).net();
    x.engine.reset();
    x.journal.reset();
    x.engine = std::make_unique<Engine>(x.cfg, x.sim, x.log);
    rep = x.engine->recover_from(path);
    pnl_recovered = x.engine->ledger().portfolio_pnl(marks).net();
    CHECK(x.engine->ledger().position(0) == at_crash[0]);
    CHECK(x.engine->ledger().position(1) == at_crash[1]);
    after = x.engine->risk().state();
    x.journal = std::make_unique<JournalWriter>(path, JournalOptions{}, JournalWriter::Open::Append);
    x.engine->attach_journal(x.journal.get());
  };
  h.act_at = kT0 + 120 * kSecond;
  h.act = crash;
  h.run(market(d));
  CHECK(rep.fills > 0);
  CHECK(pnl_recovered == doctest::Approx(pnl_at_crash));
  CHECK(after == RiskState::Disarmed);  // no trading on memory alone
  CHECK(h.engine->risk().state() == RiskState::Normal);
  CHECK(h.agrees());
  CHECK(std::stoll(h.log.fills.back()) > kT0 + 130 * kSecond);
}

TEST_CASE("a fill the venue counted but never reported halts trading") {
  Dir d;
  Config c = config();
  c.set("sim.fault.drop_report_prob", "0.2");
  c.set("engine.account_poll_s", "5");
  Harness h(c);
  h.run(market(d));
  CHECK(h.sim.stats().reports_lost > 0);
  CHECK(h.engine->risk().state() == RiskState::Halted);
  CHECK(h.engine->risk().kill_reason() == KillReason::PositionMismatch);
  CHECK(h.sim.venue_open_orders() == 0);
}
