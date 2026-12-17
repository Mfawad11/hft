// Tick-to-order latency of the production engine, in process: from the first byte of a raw venue
// message in memory to the order being handed to the gateway. Excludes the network, TLS, the kernel
// and the venue; those are measured by the paper trading run.
//
// Messages come from a recorded JSON-lines file (book topics, one symbol) and are processed in order.
//   flat out : one message after another, caches warm. The best case, useful to compare versions.
//   paced    : messages spaced by --gap-us, the thread sleeping or spinning in between. Closer to
//              live conditions, where the next message finds cold caches and a down-clocked core.
//
// usage: bench_pipeline --config FILE --messages FILE.jsonl --symbol SYM [--topic orderbook.200.] [--gap-us 0] [--sleep] [--limit N] [--cpu N]
#include <pthread.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <thread>

#include "hft/engine/engine.hpp"
#include "hft/md/bybit_simd.hpp"

using namespace hft;

namespace {

// Accepts everything instantly and confirms it on the next poll, so that the engine keeps trading.
class NullGateway final : public IOrderGateway {
 public:
  bool send(const OrderRequest& o, Nanos now) override {
    wire_ += static_cast<std::uint64_t>(o.px) ^ static_cast<std::uint64_t>(o.qty);
    live_.push_back(o);
    push({.id = o.id, .instr = o.instr, .side = o.side, .type = is_aggressive(o.tif) ? ExecType::Cancelled : ExecType::Ack, .leaves_qty = is_aggressive(o.tif) ? 0 : o.qty, .exch_ns = now, .recv_ns = now});
    return true;
  }
  bool cancel(OrderId id, InstrId i, Nanos now) override {
    const auto it = std::find_if(live_.begin(), live_.end(), [&](const OrderRequest& o) { return o.id == id; });
    if (it == live_.end()) return true;
    push({.id = id, .instr = i, .side = it->side, .type = ExecType::Cancelled, .exch_ns = now, .recv_ns = now});
    live_.erase(it);
    return true;
  }
  bool cancel_all(Nanos) override { return true; }
  bool request_account(Nanos now) override { account_at_ = now; return true; }
  bool connected() const override { return true; }
  void deliver(Engine& e, Nanos now) {
    std::vector<ExecReport> due;
    due.swap(reports_);
    for (auto& r : due) e.on_exec(r);
    if (account_at_) {
      AccountSnapshot s;
      s.exch_ns = s.recv_ns = now;
      s.complete = true;
      for (const auto& o : live_) s.open[s.n_open++] = {o.id, o.instr, o.side, o.px, o.qty, 0};
      account_at_ = 0;
      e.on_account(s);
    }
  }
  std::uint64_t checksum() const { return wire_; }

 private:
  void push(ExecReport r) { reports_.push_back(r); }
  std::vector<ExecReport> reports_;
  std::vector<OrderRequest> live_;
  Nanos account_at_ = 0;
  std::uint64_t wire_ = 0;
};

void row(const char* name, const LatencyHistogram& h) {
  std::printf("| %-13s | %9lu | %7.0f | %7lu | %7lu | %7lu | %7lu | %8lu |\n", name, h.count(), h.mean(), h.percentile(.5), h.percentile(.9), h.percentile(.99), h.percentile(.999), h.max());
}

}  // namespace

int main(int argc, char** argv) try {
  std::string config_path, file, symbol, topic = "orderbook.200.";
  std::int64_t gap_us = 0, cpu = -1;
  std::size_t limit = 200'000;
  bool sleep = false;
  std::vector<std::pair<std::string, std::string>> overrides;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&] { if (++i >= argc) throw std::runtime_error(a + " needs a value"); return std::string(argv[i]); };
    if (a == "--config") config_path = value();
    else if (a == "--messages") file = value();
    else if (a == "--symbol") symbol = value();
    else if (a == "--topic") topic = value();
    else if (a == "--gap-us") gap_us = std::stoll(value());
    else if (a == "--limit") limit = std::stoull(value());
    else if (a == "--cpu") cpu = std::stoll(value());
    else if (a == "--sleep") sleep = true;
    else if (a == "--set") { const std::string kv = value(); const auto eq = kv.find('='); overrides.emplace_back(kv.substr(0, eq), kv.substr(eq + 1)); }
    else throw std::runtime_error("unknown option " + a);
  }
  if (config_path.empty() || file.empty() || symbol.empty()) { std::cerr << "usage: see the header of bench_pipeline.cpp\n"; return 2; }
  if (cpu >= 0) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<std::size_t>(cpu), &set);
    if (::pthread_setaffinity_np(::pthread_self(), sizeof set, &set) != 0) throw std::runtime_error("cannot pin");
  }
  std::vector<std::string> lines;
  {
    std::ifstream in(file);
    if (!in) throw std::runtime_error("cannot open " + file);
    for (std::string l; lines.size() < limit && std::getline(in, l);) lines.push_back(std::move(l));
  }
  Config c = Config::load(config_path);
  for (const auto& [k, v] : overrides) c.set(k, v);
  IEngineObserver obs;
  NullGateway gw;
  Engine engine(c, gw, obs);
  engine.enable_timing(true);
  BybitDecoder decoder(engine.config().specs, topic);
  auto msg = std::make_unique<MdMsg>();
  StageHistograms h;
  LatencyHistogram total, quiet;
  const double k = TscScale::ns_per_tick();
  Nanos next_timer = 0, last = 0;
  std::uint64_t n = 0, orders = 0;

  const Nanos t_begin = mono_now();
  for (const std::string& s : lines) {
    if (gap_us > 0) {
      if (sleep) std::this_thread::sleep_for(std::chrono::microseconds(gap_us));
      else for (const Nanos until = mono_now() + gap_us * kMicro; mono_now() < until;) _mm_pause();
    }
    const std::uint64_t t0 = tsc_fenced();
    std::uint64_t t1 = 0;
    const ParseStatus st = decoder.decode(s, 0, *msg, [&](const MdMsg& m) {
      t1 = tsc_now();
      engine.on_md(m, m.h.pub_ns);
    });
    const std::uint64_t t2 = tsc_fenced();
    if (st != ParseStatus::Ok) throw std::runtime_error("unparseable message in benchmark input");
    last = msg->h.pub_ns;
    LatencySample& l = engine.sample();
    l[Stage::Parse] = t1 - t0;
    if (l[Stage::Submit]) { l[Stage::TickToOrder] = t2 - t0; ++orders; }
    l.to_ns(k);
    if (engine.decisions() > 0) {  // past the warm-up: features, strategy and risk are all active
      h.add(l);
      const auto ns = static_cast<std::uint64_t>(static_cast<double>(t2 - t0) * k);
      (l[Stage::Submit] ? total : quiet).record(ns);
      ++n;
    }
    gw.deliver(engine, last);
    if (last >= next_timer) { engine.on_timer(last); next_timer = last + 100 * kMilli; }
  }
  const double wall = static_cast<double>(mono_now() - t_begin) * 1e-9;
  std::printf("%s, %zu messages (%lu measured after warm-up), gap %ld us%s, %lu messages with order traffic, risk state %s, fast path %.1f%%, wall %.2f s, checksum %lu\n\n", symbol.c_str(), lines.size(), n,
              gap_us, gap_us ? (sleep ? " sleeping" : " spinning") : "", orders, to_string(engine.risk().state()),
              100.0 * static_cast<double>(decoder.speculative_hits()) / static_cast<double>(lines.size()), wall, gw.checksum());
  std::printf("| stage (ns)    |     count |    mean |     p50 |     p90 |     p99 |   p99.9 |      max |\n|---|---|---|---|---|---|---|---|\n");
  for (const Stage s : {Stage::Parse, Stage::Book, Stage::Features, Stage::Decide, Stage::Risk, Stage::Submit}) row(kStageNames[static_cast<std::size_t>(s)], h[s]);
  row("no order", quiet);
  row("tick to order", total);
  return 0;
} catch (const std::exception& e) {
  std::cerr << "bench_pipeline: " << e.what() << "\n";
  return 1;
}
