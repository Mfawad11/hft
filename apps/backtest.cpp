// Event-driven backtest of the production engine against the simulated venue.
//
// usage: backtest --config configs/backtest.ini --run-dir runs/<id> [--set section.key=value]... [--overwrite]
//
// [data] dir, from, to (UTC dates, inclusive) select the event logs <dir>/<SYMBOL>_<date>.evt.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iostream>

#include "hft/engine/engine.hpp"
#include "hft/engine/run_info.hpp"
#include "hft/sim/recorder.hpp"
#include "hft/sim/replay.hpp"

using namespace hft;

namespace {

class BacktestObserver final : public IEngineObserver {
 public:
  BacktestObserver(RunRecorder& rec, const std::vector<std::string>& names, const std::string& feature_path) : rec_(rec), names_(names) {
    if (feature_path.empty()) return;
    path_ = feature_path;
    f_.reset(std::fopen(path_.c_str(), "wb"));
    if (!f_) throw std::runtime_error("cannot write " + path_);
  }
  void on_fill(const EngineFill& f) override {
    const ExecReport& r = f.report;
    const double px = f.spec.price(r.last_px), qty = f.spec.qty(r.last_qty);
    rec_.fill({r.recv_ns, r.exch_ns, f.spec.symbol, r.side, px, qty, px * qty, r.fee, r.maker,
               f.strategy < names_.size() ? std::string_view(names_[f.strategy]) : "none", r.id, r.exec_id, f.mid, f.spec.qty(f.position_after)});
    volume_[f.spec.symbol] += qty;
    if (!f_ || !f.features) return;
    struct { std::int64_t ts; double instr, side, px, qty, maker; std::array<double, kNumFeatures> v; double valid; } row{
        r.exch_ns, static_cast<double>(r.instr), static_cast<double>(sign(r.side)), px, qty, r.maker ? 1.0 : 0.0, f.features->v, f.features->valid ? 1.0 : 0.0};
    if (std::fwrite(&row, sizeof row, 1, f_.get()) != 1) throw std::runtime_error("write failed: " + path_);
    ++rows_;
  }
  void on_equity(const EquitySample& s) override {
    rec_.equity({s.ts_ns, s.equity, s.pnl.realized, s.pnl.unrealized, s.pnl.fees, s.pnl.funding, s.gross_exposure, s.net_exposure, s.drawdown, s.open_orders, s.strategy_pnl});
  }
  void on_alert(std::string_view what, Nanos now) override {
    if (++alerts_ <= 50) std::fprintf(stderr, "[%s] %.*s\n", utc_string(now).c_str(), static_cast<int>(what.size()), what.data());
  }
  // Same container as feature_dump so that research/data.py reads both.
  void finish(const std::string& symbols) {
    if (!f_) return;
    f_.reset();
    std::string s = "{\"dtype\": [[\"ts_ns\", \"<i8\"], [\"instr\", \"<f8\"], [\"side\", \"<f8\"], [\"px\", \"<f8\"], [\"qty\", \"<f8\"], [\"maker\", \"<f8\"]";
    for (const auto n : kFeatureNames) s += ", [\"" + std::string(n) + "\", \"<f8\"]";
    s += ", [\"valid\", \"<f8\"]], \"rows\": " + std::to_string(rows_) + ", \"symbols\": \"" + symbols + "\"}\n";
    sim::write_file_atomic(path_ + ".json", s);
  }
  const std::map<std::string, double>& volume() const { return volume_; }

 private:
  struct Close { void operator()(std::FILE* f) const { std::fclose(f); } };
  RunRecorder& rec_;
  std::vector<std::string> names_;
  std::string path_;
  std::unique_ptr<std::FILE, Close> f_;
  std::map<std::string, double> volume_;
  std::uint64_t rows_ = 0, alerts_ = 0;
};

}  // namespace

int main(int argc, char** argv) try {
  std::string config_path, run_dir;
  bool overwrite = false;
  std::vector<std::pair<std::string, std::string>> overrides;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&] { if (++i >= argc) throw std::runtime_error(a + " needs a value"); return std::string(argv[i]); };
    if (a == "--config") config_path = value();
    else if (a == "--run-dir") run_dir = value();
    else if (a == "--overwrite") overwrite = true;
    else if (a == "--set") {
      const std::string kv = value();
      const auto eq = kv.find('=');
      if (eq == std::string::npos) throw std::runtime_error("--set expects section.key=value");
      overrides.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    } else throw std::runtime_error("unknown option " + a);
  }
  if (config_path.empty() || run_dir.empty()) {
    std::cerr << "usage: backtest --config FILE --run-dir DIR [--set section.key=value]... [--overwrite]\n";
    return 2;
  }
  Config c = Config::load(config_path);
  for (const auto& [k, v] : overrides) c.set(k, v);
  if (c.str("mode.trading", "backtest") != "backtest") throw std::runtime_error("this program only runs mode.trading = backtest");

  const EngineConfig ec = EngineConfig::from_config(c);
  const std::string dir = c.str("data.dir", "data/events"), funding_dir = c.str("data.funding_dir", "data");
  const std::vector<std::string> days = date_range(c.str("data.from"), c.str("data.to"));
  std::vector<SymbolSource> sources;
  RunMeta meta;
  for (std::size_t i = 0; i < ec.specs.size(); ++i) {
    SymbolSource s;
    for (const auto& d : days) s.event_files.push_back(dir + "/" + ec.specs[i].symbol + "_" + d + ".evt");
    const std::string funding = funding_dir + "/funding_" + ec.specs[i].symbol + ".csv";
    if (i < ec.n_traded) {
      if (!std::filesystem::exists(funding)) throw std::runtime_error("missing funding history " + funding + ": costs would be understated");
      s.funding_file = funding;
    }
    meta.data_files.insert(meta.data_files.end(), s.event_files.begin(), s.event_files.end());
    meta.symbols.push_back(ec.specs[i].symbol);
    meta.fees[ec.specs[i].symbol] = ec.fees[i];
    sources.push_back(std::move(s));
  }

  const SimConfig sc = SimConfig::from_config(c);
  const ReplayConfig rc = ReplayConfig::from_config(c);
  SimExchange sim(sc, ec.specs);
  RunRecorder rec(run_dir, ec.strategies, overwrite);
  BacktestObserver obs(rec, ec.strategies, ec.keep_feature_history ? run_dir + "/fill_features.f64" : "");
  Engine engine(c, sim, obs);
  c.check_all_used();
  rec.config(to_ini(c));

  ReplayDriver driver(rc, sim, engine);
  const auto t0 = std::chrono::steady_clock::now();
  const ReplayStats st = driver.run(sources);
  const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  std::string symbols;
  for (const auto& s : meta.symbols) symbols += (symbols.empty() ? "" : ",") + s;
  obs.finish(symbols);
  meta.run_id = std::filesystem::path(run_dir).filename();
  meta.mode = "backtest";
  meta.config_hash = c.hash();
  meta.start_ns = st.first_exch_ns;
  meta.end_ns = st.last_exch_ns;
  meta.seed = sc.seed;
  meta.latency = {{"order", sc.order_latency}, {"ack", sc.ack_latency}, {"book", rc.book_latency}, {"trade", rc.trade_latency}};
  rec.meta(meta);
  rec.summary(summarise(engine));
  rec.latency({{"order_ack", engine.ack_latency()}});
  rec.flush();

  const Pnl p = engine.ledger().portfolio_pnl(engine.marks());
  const TripStats t = engine.ledger().portfolio_trips();
  std::printf("{\"run\":\"%s\",\"net\":%.4f,\"realized\":%.4f,\"unrealized\":%.4f,\"fees\":%.4f,\"funding\":%.4f,\"fills\":%lu,\"turnover\":%.0f,\"net_bps_of_turnover\":%.3f,"
              "\"trips\":%lu,\"win_rate\":%.4f,\"risk_state\":\"%s\",\"messages\":%lu,\"wall_s\":%.1f}\n",
              run_dir.c_str(), p.net(), p.realized, p.unrealized, p.fees, p.funding, engine.ledger().portfolio_fills(), turnover(engine),
              turnover(engine) > 0 ? p.net() / turnover(engine) * 1e4 : 0.0, t.trips, t.win_rate().value_or(0), to_string(engine.risk().state()), st.messages(), wall);
  return 0;
} catch (const std::exception& e) {
  std::cerr << "backtest: " << e.what() << "\n";
  return 1;
}
