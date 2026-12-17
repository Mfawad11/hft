// Writes the run directory described in docs/contracts.md. Used by the backtest and the paper app, so
// that both produce the same files and the same analytics apply to both.
#pragma once
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "hft/core/histogram.hpp"
#include "hft/sim/sim_exchange.hpp"

namespace hft {
namespace sim {

// Minimal JSON emitter. Commas, escaping and non-finite numbers (written as null, since JSON has no
// NaN and a made-up 0 would be a lie) are handled here and nowhere else.
class JsonWriter {
 public:
  JsonWriter& begin_object() { return open('{'); }
  JsonWriter& end_object() { return close('}'); }
  JsonWriter& begin_array() { return open('['); }
  JsonWriter& end_array() { return close(']'); }
  JsonWriter& key(std::string_view k) {
    separate();
    quote(k);
    out_ += ':';
    comma_ = false;
    return *this;
  }
  JsonWriter& null() { return raw("null"); }
  JsonWriter& value(std::string_view s) {
    separate();
    quote(s);
    comma_ = true;
    return *this;
  }
  JsonWriter& value(const char* s) { return value(std::string_view(s)); }
  JsonWriter& value(const std::string& s) { return value(std::string_view(s)); }
  JsonWriter& value(std::same_as<bool> auto b) { return raw(b ? "true" : "false"); }
  template <class T>
    requires(std::integral<T> && !std::same_as<T, bool>)
  JsonWriter& value(T v) { return number(v); }
  JsonWriter& value(double v) { return std::isfinite(v) ? number(v) : null(); }  // shortest exact form
  template <class T>
  JsonWriter& field(std::string_view k, const T& v) { return key(k).value(v); }
  const std::string& str() const { return out_; }

 private:
  JsonWriter& open(char c) { separate(); out_ += c; comma_ = false; return *this; }
  JsonWriter& close(char c) { out_ += c; comma_ = true; return *this; }
  JsonWriter& raw(std::string_view s) { separate(); out_ += s; comma_ = true; return *this; }
  template <class T>
  JsonWriter& number(T v) {
    char b[32];
    return raw({b, static_cast<std::size_t>(std::to_chars(b, b + sizeof b, v).ptr - b)});
  }
  void separate() { if (comma_) out_ += ','; }
  void quote(std::string_view s) {
    out_ += '"';
    for (const char c : s) {
      if (c == '"' || c == '\\') { out_ += '\\'; out_ += c; }
      else if (c == '\n') out_ += "\\n";
      else if (static_cast<unsigned char>(c) < 0x20) {
        char b[8];
        std::snprintf(b, sizeof b, "\\u%04x", c);
        out_ += b;
      } else out_ += c;
    }
    out_ += '"';
  }
  std::string out_;
  bool comma_ = false;
};

// Readers (dashboard, reports) never see a half-written file under its final name.
inline void write_file_atomic(const std::string& path, std::string_view content) {
  const std::string tmp = path + ".tmp";
  std::FILE* f = std::fopen(tmp.c_str(), "wb");
  if (!f) throw std::runtime_error("cannot write " + tmp);
  const bool ok = std::fwrite(content.data(), 1, content.size(), f) == content.size();
  if ((std::fclose(f) != 0) | !ok) throw std::runtime_error("write failed: " + tmp);
  std::filesystem::rename(tmp, path);
}

inline void write_latency(JsonWriter& j, const std::map<std::string, LatencyHistogram>& stages) {
  j.begin_object();
  for (const auto& [stage, h] : stages) {
    j.key(stage).begin_object();
    j.field("count", h.count()).field("mean", h.mean()).field("p50", h.percentile(0.50)).field("p90", h.percentile(0.90));
    j.field("p99", h.percentile(0.99)).field("p999", h.percentile(0.999)).field("max", h.max()).end_object();
  }
  j.end_object();
}

// Identifies the binary well enough to question a result: compiler, optimisation, sanitizers.
inline std::string build_info() {
  std::string s = "g++ " __VERSION__;
#ifdef __OPTIMIZE__
  s += " optimised";
#else
  s += " unoptimised";
#endif
#ifdef __AVX2__
  s += " avx2";
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  s += " sanitized";
#endif
  return s;
}

}  // namespace sim

struct FillRow {
  Nanos recv_ns = 0, exch_ns = 0;
  std::string_view symbol;
  Side side = Side::Buy;
  double px = 0, qty = 0, notional = 0, fee = 0;  // price and base units, quote currency
  bool maker = false;
  std::string_view strategy;
  OrderId order_id = 0;
  std::uint64_t exec_id = 0;
  double mid = 0;             // mid price known locally at recv_ns
  double position_after = 0;  // signed, base units
};

struct EquityRow {
  Nanos ts_ns = 0;
  double equity = 0, realized = 0, unrealized = 0, fees = 0, funding = 0;
  double gross_exposure = 0, net_exposure = 0, drawdown = 0;
  std::size_t open_orders = 0;
  std::span<const double> strategy_pnl;  // same order as the names given to the recorder
};

struct RunMeta {
  std::string run_id;
  std::string mode;  // backtest, paper or live
  std::uint64_t config_hash = 0;
  std::vector<std::string> symbols;
  Nanos start_ns = 0, end_ns = 0;
  std::uint64_t seed = 0;
  std::map<std::string, FeeSchedule> fees;           // by symbol
  std::map<std::string, sim::LatencyModel> latency;  // by path: order, ack, book, trade
  std::vector<std::string> data_files;
  std::string build = sim::build_info();
};

struct RunSummary {
  std::uint64_t orders = 0, acks = 0, rejects = 0, cancels = 0, fills = 0;
  std::map<std::string, std::uint64_t> risk_rejects;  // by reason
  std::map<std::string, std::uint64_t> feed_faults;   // by kind
  std::map<std::string, double> regime_occupancy;     // share of time, 0..1
  std::map<std::string, double> extra;                // e.g. participation rate per symbol
};

class RunRecorder {
 public:
  // Creates `dir`. Refuses to overwrite an earlier run unless told to: results are evidence.
  RunRecorder(std::string dir, std::vector<std::string> strategies, bool overwrite = false)
      : dir_(std::move(dir)), n_strategies_(strategies.size()) {
    namespace fs = std::filesystem;
    if (!overwrite && fs::exists(fs::path(dir_) / "fills.csv")) throw std::runtime_error("run directory already used: " + dir_);
    std::string head = "ts_ns,equity,realized,unrealized,fees,funding,gross_exposure,net_exposure,drawdown,open_orders";
    for (const std::string& s : strategies) {
      if (s.find_first_of(",\"\n\r") != std::string::npos) throw std::invalid_argument("strategy name is not CSV safe: " + s);
      head += ",pnl_" + s;
    }
    fs::create_directories(dir_);
    fills_ = open("fills.csv");
    equity_ = open("equity.csv");
    put(fills_, "recv_ns,exch_ns,symbol,side,px,qty,notional,fee,maker,strategy,order_id,exec_id,mid,position_after\n");
    put(equity_, head + "\n");
  }

  void fill(const FillRow& r) {
    Line l;
    l.add(r.recv_ns).add(r.exch_ns).add(r.symbol).add(to_string(r.side)).add(r.px).add(r.qty).add(r.notional).add(r.fee);
    l.add(r.maker ? 1 : 0).add(r.strategy).add(r.order_id).add(r.exec_id).add(r.mid).add(r.position_after);
    put(fills_, l.finish());
  }
  void equity(const EquityRow& r) {
    if (r.strategy_pnl.size() != n_strategies_) throw std::invalid_argument("equity row: wrong number of strategies");
    Line l;
    l.add(r.ts_ns).add(r.equity).add(r.realized).add(r.unrealized).add(r.fees).add(r.funding);
    l.add(r.gross_exposure).add(r.net_exposure).add(r.drawdown).add(r.open_orders);
    for (const double p : r.strategy_pnl) l.add(p);
    put(equity_, l.finish());
  }
  // Call from a timer in long-running (paper) sessions so that a crash loses little.
  void flush() {
    if (std::fflush(fills_.get()) != 0 || std::fflush(equity_.get()) != 0) throw std::runtime_error("flush failed in " + dir_);
  }

  void config(std::string_view ini_text) { sim::write_file_atomic(dir_ + "/config.ini", ini_text); }
  void meta(const RunMeta& m) {
    if (m.mode != "backtest" && m.mode != "paper" && m.mode != "live") throw std::invalid_argument("unknown run mode: " + m.mode);
    char hash[17];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(m.config_hash));
    sim::JsonWriter j;
    j.begin_object().field("run_id", m.run_id).field("mode", m.mode).field("config_hash", hash);
    strings(j, "symbols", m.symbols);
    j.field("start_ns", m.start_ns).field("end_ns", m.end_ns).field("seed", m.seed).key("fees").begin_object();
    for (const auto& [symbol, f] : m.fees)
      j.key(symbol).begin_object().field("maker_bps", f.maker_bps).field("taker_bps", f.taker_bps).end_object();
    j.end_object().key("latency").begin_object();
    for (const auto& [path, l] : m.latency)
      j.key(path).begin_object().field("base_ns", l.base).field("jitter_median_ns", l.jitter_median).field("jitter_sigma", l.jitter_sigma).end_object();
    j.end_object();
    strings(j, "data_files", m.data_files);
    j.field("build", m.build).end_object();
    sim::write_file_atomic(dir_ + "/meta.json", j.str() + "\n");
  }
  void summary(const RunSummary& s) {
    sim::JsonWriter j;
    j.begin_object().field("orders", s.orders).field("acks", s.acks).field("rejects", s.rejects).field("cancels", s.cancels).field("fills", s.fills);
    numbers(j, "risk_rejects", s.risk_rejects);
    numbers(j, "feed_faults", s.feed_faults);
    numbers(j, "regime_occupancy", s.regime_occupancy);
    numbers(j, "extra", s.extra);
    j.end_object();
    sim::write_file_atomic(dir_ + "/summary.json", j.str() + "\n");
  }
  void latency(const std::map<std::string, LatencyHistogram>& stages) {
    sim::JsonWriter j;
    sim::write_latency(j, stages);
    sim::write_file_atomic(dir_ + "/latency.json", j.str() + "\n");
  }
  const std::string& dir() const { return dir_; }

 private:
  // One CSV line. Twelve significant digits print prices without binary noise (0.1237, not
  // 0.12370000000000001) and resolve a micro-dollar on a million.
  class Line {
   public:
    Line& add(std::string_view s) { s_ += s; s_ += ','; return *this; }
    Line& add(const char* s) { return add(std::string_view(s)); }
    Line& add(double v) {
      char b[40];
      return add({b, static_cast<std::size_t>(std::to_chars(b, b + sizeof b, v, std::chars_format::general, 12).ptr - b)});
    }
    Line& add(std::integral auto v) {
      char b[24];
      return add({b, static_cast<std::size_t>(std::to_chars(b, b + sizeof b, v).ptr - b)});
    }
    const std::string& finish() { s_.back() = '\n'; return s_; }

   private:
    std::string s_;
  };

  struct Close { void operator()(std::FILE* f) const { std::fclose(f); } };
  using File = std::unique_ptr<std::FILE, Close>;

  File open(const char* name) {
    File f(std::fopen((dir_ + "/" + name).c_str(), "wb"));
    if (!f) throw std::runtime_error("cannot create " + dir_ + "/" + name);
    std::setvbuf(f.get(), nullptr, _IOFBF, 1 << 16);
    return f;
  }
  void put(const File& f, std::string_view s) {
    if (std::fwrite(s.data(), 1, s.size(), f.get()) != s.size()) throw std::runtime_error("write failed in " + dir_);
  }
  static void strings(sim::JsonWriter& j, std::string_view k, const std::vector<std::string>& v) {
    j.key(k).begin_array();
    for (const std::string& s : v) j.value(s);
    j.end_array();
  }
  template <class M>
  static void numbers(sim::JsonWriter& j, std::string_view k, const M& m) {
    j.key(k).begin_object();
    for (const auto& [name, v] : m) j.field(name, v);
    j.end_object();
  }

  std::string dir_;
  std::size_t n_strategies_;
  File fills_, equity_;
};

}  // namespace hft
