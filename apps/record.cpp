// Records live public market data into event logs, one per symbol, and reports feed quality.
// Read-only: no credentials, no order entry.
//
// usage: record --out DIR [--seconds 120] [--symbols ADAUSDT,DOGEUSDT,BTCUSDT] [--depth 50]
//               [--url wss://stream.bybit.com/v5/public/linear] [--rest https://api.bybit.com] [--raw]
//
// The logs differ from the archive ones in one respect: pub_ns is our receive time (raw local clock),
// not the venue's publish time. Replay them with a feed latency of 0. --raw also keeps every payload
// as received (raw.jsonl) for independent checks.
#include <signal.h>

#include <atomic>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>

#include "hft/md/book.hpp"
#include "hft/md/event_log.hpp"
#include "hft/net/bybit_public_feed.hpp"
#include "hft/net/bybit_rest.hpp"

using namespace hft;

namespace {

std::atomic<bool> g_stop{false};

// Writes one symbol's messages in exchange-time order. Book messages keep their arrival order (their
// ids form a chain and a Disconnect belongs exactly where it happened), so a timestamp that steps
// back at a re-subscription is clamped. Trades travel on another topic and are merged in by time;
// on a tie they go first, because the book update already reflects them.
class OrderedLog {
 public:
  OrderedLog(const std::string& path, const InstrumentSpec& spec) : out_(path, spec) {}
  void add(const MdMsg& m) {
    const bool trade = m.h.type == MsgType::Trade;
    Nanos& last = trade ? last_trade_ : last_book_;
    const auto* p = reinterpret_cast<const char*>(&m);
    std::vector<char> bytes(p, p + m.byte_size());
    if (m.h.exch_ns < last) {
      reinterpret_cast<MsgHeader*>(bytes.data())->exch_ns = last;
      ++clamped_;
    }
    last = std::max(last, m.h.exch_ns);
    (trade ? trades_ : books_).push_back({last, m.h.pub_ns, std::move(bytes)});
  }
  // Everything received before `horizon` is final: the other topic cannot be that late any more.
  void flush(Nanos horizon) {
    while (true) {
      const bool t = !trades_.empty(), b = !books_.empty();
      if (!t && !b) return;
      const bool take_trade = t && (!b || trades_.front().exch_ns <= books_.front().exch_ns);
      auto& q = take_trade ? trades_ : books_;
      if (!(t && b) && q.front().recv_ns >= horizon) return;
      // A queue that was empty while we waited out the horizon may still deliver an older time later.
      if (q.front().exch_ns < written_) { reinterpret_cast<MsgHeader*>(q.front().bytes.data())->exch_ns = written_; ++clamped_; }
      written_ = std::max(written_, q.front().exch_ns);
      out_.write_raw(q.front().bytes.data(), q.front().bytes.size());
      q.pop_front();
    }
  }
  void finalise() {
    flush(std::numeric_limits<Nanos>::max());
    out_.finalise();
  }
  std::uint64_t clamped() const { return clamped_; }

 private:
  struct Item { Nanos exch_ns, recv_ns; std::vector<char> bytes; };
  EventLogWriter out_;
  std::deque<Item> trades_, books_;
  Nanos last_trade_ = 0, last_book_ = 0, written_ = 0;
  std::uint64_t clamped_ = 0;
};

struct SymbolStats {
  std::uint64_t books = 0, trades = 0, disconnects = 0, book_faults = 0;
  LatencyHistogram book_delay, trade_delay;
  std::uint64_t negative = 0;  // arrived "before" it happened: clock error larger than the delay
  L2Book book;
};

std::string percentiles(const LatencyHistogram& h, double unit) {
  char b[256];
  std::snprintf(b, sizeof b, "{\"count\":%llu,\"p50\":%.2f,\"p90\":%.2f,\"p99\":%.2f,\"p999\":%.2f,\"max\":%.2f}", static_cast<unsigned long long>(h.count()),
                static_cast<double>(h.percentile(.5)) / unit, static_cast<double>(h.percentile(.9)) / unit, static_cast<double>(h.percentile(.99)) / unit,
                static_cast<double>(h.percentile(.999)) / unit, static_cast<double>(h.max()) / unit);
  return b;
}

}  // namespace

int main(int argc, char** argv) try {
  std::map<std::string, std::string> opt = {{"seconds", "120"}, {"symbols", "ADAUSDT,DOGEUSDT,BTCUSDT"}, {"depth", "50"},
                                            {"url", net::PublicFeedConfig{}.url}, {"rest", "https://api.bybit.com"}, {"out", ""}};
  bool raw = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--raw") { raw = true; continue; }
    if (!a.starts_with("--") || !opt.count(a.substr(2)) || i + 1 >= argc) throw std::runtime_error("unknown or incomplete option " + a);
    opt[a.substr(2)] = argv[++i];
  }
  if (opt["out"].empty()) throw std::runtime_error("--out DIR is required");
  const std::string dir = opt["out"];
  std::filesystem::create_directories(dir);

  net::BybitRest rest(opt["rest"]);
  const net::ClockOffset before = rest.measure_clock_offset();
  std::vector<InstrumentSpec> specs;
  std::istringstream names(opt["symbols"]);
  for (std::string s; std::getline(names, s, ',');) specs.push_back(rest.instrument(s));

  SpscRing<MdMsg> ring(1024);
  net::PublicFeedConfig cfg;
  cfg.url = opt["url"];
  cfg.depth = std::stoi(opt["depth"]);
  std::vector<std::unique_ptr<OrderedLog>> logs;
  for (const auto& s : specs) logs.push_back(std::make_unique<OrderedLog>(dir + "/" + s.symbol + "_live.evt", s));
  std::vector<SymbolStats> st(specs.size());

  net::BybitPublicFeed feed(cfg, specs, ring);
  std::unique_ptr<std::FILE, int (*)(std::FILE*)> tap(raw ? std::fopen((dir + "/raw.jsonl").c_str(), "wb") : nullptr, std::fclose);
  if (tap) feed.set_raw_tap([f = tap.get()](std::string_view p, Nanos) { std::fwrite(p.data(), 1, p.size(), f); std::fputc('\n', f); });
  for (const int sig : {SIGINT, SIGTERM}) ::signal(sig, [](int) { g_stop = true; });

  auto drain = [&] {
    while (const MdMsg* m = ring.front()) {
      SymbolStats& s = st[m->h.instr];
      if (m->h.type == MsgType::Disconnect) {
        ++s.disconnects;
        s.book.invalidate();
      } else {
        const Nanos delay = m->h.pub_ns + before.offset_ns() - m->h.exch_ns;
        if (delay < 0) ++s.negative;
        (m->is_book() ? s.book_delay : s.trade_delay).record(static_cast<std::uint64_t>(std::max<Nanos>(delay, 0)));
        if (!m->is_book()) ++s.trades;
        else { ++s.books; if (s.book.apply(*m) != BookStatus::Ok) ++s.book_faults; }
      }
      logs[m->h.instr]->add(*m);
      ring.pop();
    }
  };
  feed.start();
  const Nanos end = mono_now() + static_cast<Nanos>(std::stod(opt["seconds"]) * 1e9);
  while (mono_now() < end && !g_stop) {
    drain();
    for (auto& l : logs) l->flush(wall_now() - 2 * kSecond);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  const bool synced = feed.stats().synced;
  feed.stop();
  // Judge the books before the final Disconnect notices, which only reflect our own shutdown.
  std::vector<bool> valid;
  for (const auto& s : st) valid.push_back(s.book.valid());
  drain();
  for (auto& l : logs) l->finalise();

  const net::ClockOffset after = rest.measure_clock_offset();
  const net::FeedStats f = feed.stats();
  std::ostringstream o;
  o << "{\"seconds\":" << opt["seconds"] << ",\"depth\":" << cfg.depth << ",\n \"clock\":{\"offset_ms_before\":" << static_cast<double>(before.offset_ns()) / 1e6
    << ",\"offset_ms_after\":" << static_cast<double>(after.offset_ns()) / 1e6 << ",\"error_bound_ms\":" << static_cast<double>(std::max(before.error_bound_ns(), after.error_bound_ns())) / 1e6
    << ",\"min_rtt_ms\":" << static_cast<double>(before.min_rtt_ns()) / 1e6 << "},\n \"feed\":{\"messages\":" << f.messages << ",\"bytes\":" << f.bytes << ",\"snapshots\":" << f.snapshots
    << ",\"deltas\":" << f.deltas << ",\"fast_path\":" << f.fast_path << ",\"trades\":" << f.trades << ",\"gaps\":" << f.gaps << ",\"ring_full\":" << f.ring_full << ",\"parse_errors\":" << f.parse_errors
    << ",\"duplicates\":" << f.duplicates << ",\"resubscribes\":" << f.resubscribes << ",\"reconnects\":" << f.reconnects << ",\"synced_at_end\":" << (synced ? "true" : "false")
    << "},\n \"decode_ns\":" << percentiles(feed.parse_latency(), 1) << ",\n \"symbols\":{";
  for (std::size_t i = 0; i < specs.size(); ++i) {
    const SymbolStats& s = st[i];
    o << (i ? "," : "") << "\n  \"" << specs[i].symbol << "\":{\"book_messages\":" << s.books << ",\"trades\":" << s.trades << ",\"disconnects\":" << s.disconnects << ",\"book_faults\":" << s.book_faults
      << ",\"book_valid_at_end\":" << (valid[i] ? "true" : "false") << ",\"clamped_timestamps\":" << logs[i]->clamped() << ",\"negative_delays\":" << s.negative
      << ",\n    \"book_delay_ms\":" << percentiles(s.book_delay, 1e6) << ",\n    \"trade_delay_ms\":" << percentiles(s.trade_delay, 1e6) << "}";
  }
  o << "}}\n";
  std::cout << o.str();
  std::ofstream(dir + "/record.json") << o.str();
  if (!feed.last_error().empty()) std::cerr << "last feed error: " << feed.last_error() << "\n";
  return f.synced || synced ? 0 : 1;
} catch (const std::exception& e) {
  std::cerr << "record: " << e.what() << "\n";
  return 1;
}
