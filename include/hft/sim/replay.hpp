// Replay driver: merges market data, the simulated venue and client-side deliveries into one total
// order. The same object steps the simulator with live messages for paper trading.
//
// Order of events. All event times lie on one UTC axis and are processed in increasing order. Ties:
//   1. market events at the venue    4. funding
//   2. request arrivals at the venue 5. market data deliveries (by instrument, trades before books)
//   3. client events (link, execs)   6. timer
// Venue before client on ties cannot leak information: a decision taken at local time t reaches the
// venue at t + latency >= t, after every market event stamped <= t, as the tie rule demands.
//
// Causality. The venue is never advanced beyond the instant the client is living in, so when an order
// is sent, no market event later than `now` has been processed yet and none can influence the client.
//
// Zero copy. Pending deliveries are pointers into the memory-mapped logs, which stay mapped until run()
// returns. Logs store instrument 0, the mapping is read-only, and making it copy-on-write would turn
// whole files into anonymous memory. So the venue side receives the id as an argument, and the client
// side gets the message itself if the id already matches, else a copy of its used bytes (typically
// 64, rarely more than 250) in one reusable buffer. Engines must not keep the reference.
#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "hft/engine/interfaces.hpp"
#include "hft/md/event_log.hpp"
#include "hft/sim/sim_exchange.hpp"

namespace hft {

// "2026-12-01" or "2026-12-01T09:30:00", UTC.
inline Nanos parse_utc(const std::string& s) {
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
  const int n = std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &sec);
  const std::chrono::year_month_day date{std::chrono::year{y}, std::chrono::month{static_cast<unsigned>(mo)},
                                         std::chrono::day{static_cast<unsigned>(d)}};
  if ((n != 3 && n != 6) || !date.ok() || h < 0 || h > 23 || mi < 0 || mi > 59 || sec < 0 || sec > 59)
    throw std::runtime_error("not a UTC date or time: " + s);
  const Nanos days = std::chrono::sys_days{date}.time_since_epoch().count();
  return days * kDay + (h * 3600 + mi * 60 + sec) * kSecond;
}

struct ReplayConfig {
  sim::LatencyModel book_latency;   // venue publish time -> local receive time
  sim::LatencyModel trade_latency;  // execution time -> local receive time
  Nanos timer_interval = 100 * kMilli;  // 0 disables on_timer
  Nanos start_ns = 0;                   // earlier messages only build the opening book
  Nanos end_ns = sim::kNever;           // last exchange time replayed
  Nanos drain_ns = 2 * kSecond;         // after the last message, keep processing what is in flight
  // Live only. Without new messages, requests are admitted once this much time has passed since their
  // arrival, because by then every earlier market event has surely been received.
  Nanos live_settle_ns = 250 * kMilli;
  std::uint64_t seed = 1;

  static ReplayConfig from_config(const Config& c) {
    ReplayConfig r;
    r.book_latency = sim::LatencyModel::from_config(c, "replay.book");
    r.trade_latency = sim::LatencyModel::from_config(c, "replay.trade");
    r.timer_interval = c.integer("replay.timer_interval_ms", 100) * kMilli;
    r.drain_ns = c.integer("replay.drain_ms", 2000) * kMilli;
    r.live_settle_ns = c.integer("replay.live_settle_ms", 250) * kMilli;
    if (c.has("replay.start")) r.start_ns = parse_utc(c.str("replay.start"));
    if (c.has("replay.end")) r.end_ns = parse_utc(c.str("replay.end"));
    r.seed = static_cast<std::uint64_t>(c.integer("sim.seed", 1));
    if (r.timer_interval < 0 || r.drain_ns < 0 || r.live_settle_ns < 0 || r.end_ns <= r.start_ns)
      throw std::invalid_argument("invalid replay configuration");
    return r;
  }
};

struct SymbolSource {
  std::vector<std::string> event_files;  // consecutive logs in time order, e.g. one per day
  std::string funding_file;              // lines "ns,rate"; empty for none
};

struct ReplayStats {
  std::uint64_t books = 0, trades = 0, timers = 0, fundings = 0;
  std::uint64_t out_of_order = 0;  // messages stamped earlier than their predecessor in the same log
  Nanos first_exch_ns = 0, last_exch_ns = 0;
  std::uint64_t messages() const { return books + trades; }
};

namespace sim {

// One symbol's chain of event logs, presented as a single stream. Daily archives overlap by a fraction of a
// second at midnight: the tail of a file that lies beyond the start of the next one is skipped, because
// the next file opens with a complete snapshot.
class SymbolFeed {
 public:
  SymbolFeed(const SymbolSource& src, const InstrumentSpec& spec, Nanos start, Nanos end) : end_(end) {
    files_.reserve(src.event_files.size());
    for (const std::string& path : src.event_files) {  // all opened up front: a bad file fails before the run
      const LogFileHeader& h = files_.emplace_back(path).header();
      if (spec.symbol != h.symbol || std::abs(h.tick_size / spec.tick_size - 1) > 1e-9 || std::abs(h.lot_size / spec.lot_size - 1) > 1e-9)
        throw std::runtime_error("event log does not match instrument " + spec.symbol + ": " + path);
    }
    for (std::size_t i = 0; i < files_.size(); ++i) starts_.push_back(start_of(i));
    if (!std::is_sorted(starts_.begin(), starts_.end())) throw std::runtime_error("event logs are not in time order");
    starts_.push_back(kNever);
    next_file_ns_ = starts_[std::min<std::size_t>(1, files_.size())];
    head_ = read();
    if (start > 0) skip_to(start);
  }
  const MdMsg* head() const { return head_; }
  Nanos head_ns() const { return head_ && head_->h.exch_ns <= end_ ? head_->h.exch_ns : kNever; }
  void advance() {
    head_ = resume_ ? std::exchange(resume_, nullptr) : read();
  }

 private:
  const MdMsg* read() {
    while (file_ < files_.size()) {
      if (const MdMsg* m = files_[file_].next()) {
        if (m->h.exch_ns > next_file_ns_) {
          if (m->h.exch_ns - next_file_ns_ > kMaxOverlap) throw std::runtime_error("event logs are not in time order");
          continue;
        }
        return m;
      }
      ++file_;
      next_file_ns_ = starts_[std::min(file_ + 1, files_.size())];
    }
    return nullptr;
  }
  Nanos start_of(std::size_t file) {  // first timestamp of a file that has not been read yet
    const MdMsg* m = files_[file].next();
    const Nanos t = m ? m->h.exch_ns : kNever;
    files_[file].rewind();
    return t;
  }
  // Folds the messages before `start` into one opening snapshot that keeps its original timestamps.
  void skip_to(Nanos start) {
    const auto book = std::make_unique<L2Book>();
    MsgHeader last{};
    for (; head_ && head_->h.exch_ns < start; head_ = read()) {
      if (head_->h.type == MsgType::Disconnect) book->invalidate();
      else if (head_->is_book() && book->apply(*head_) == BookStatus::Ok) last = head_->h;
    }
    if (!head_ || !book->valid()) return;
    const std::size_t nb = book->bids().size(), na = book->asks().size();
    if (nb + na > kMaxMsgLevels) throw std::runtime_error("opening book exceeds the message capacity");
    opening_ = std::make_unique<MdMsg>();
    opening_->h = last;
    if (last.type == MsgType::Delta) opening_->h.type = MsgType::Snapshot;
    opening_->h.n_bids = static_cast<std::uint16_t>(nb);
    opening_->h.n_asks = static_cast<std::uint16_t>(na);
    for (std::size_t i = 0; i < nb; ++i) opening_->levels[i] = book->bids().at(i);
    for (std::size_t i = 0; i < na; ++i) opening_->levels[nb + i] = book->asks().at(i);
    resume_ = head_;
    head_ = opening_.get();
  }

  std::vector<EventLogReader> files_;
  std::size_t file_ = 0;
  static constexpr Nanos kMaxOverlap = 5 * kSecond;
  std::vector<Nanos> starts_;  // first timestamp of each file, then kNever
  Nanos next_file_ns_ = kNever;
  Nanos end_;
  const MdMsg* head_ = nullptr;
  const MdMsg* resume_ = nullptr;
  std::unique_ptr<MdMsg> opening_;
};

struct FundingEvent { Nanos ts_ns; InstrId instr; double rate; };

inline void load_funding(const std::string& path, InstrId instr, std::vector<FundingEvent>& out) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open funding file: " + path);
  for (std::string line; std::getline(in, line);) {
    if (line.empty()) continue;
    long long ts = 0;
    double rate = 0;
    if (std::sscanf(line.c_str(), "%lld,%lf", &ts, &rate) != 2) throw std::runtime_error("bad funding line in " + path + ": " + line);
    out.push_back({ts, instr, rate});
  }
}

}  // namespace sim

class ReplayDriver {
 public:
  ReplayDriver(const ReplayConfig& cfg, SimExchange& sim, ITradingEngine& engine)
      : cfg_(cfg), sim_(sim), engine_(engine), scratch_(std::make_unique<MdMsg>()) {}

  // Replays `sources` (index = instrument id in the simulator) from start to end.
  ReplayStats run(std::span<const SymbolSource> sources) {
    using sim::kNever;
    if (sources.size() != sim_.instruments()) throw std::invalid_argument("replay needs one source per simulated instrument");
    ReplayStats st;
    feeds_.clear();
    feeds_.reserve(sources.size());
    streams_.clear();
    market_due_.fill(kNever);
    local_due_.fill(kNever);
    std::vector<sim::FundingEvent> funding;
    for (std::size_t i = 0; i < sources.size(); ++i) {
      const auto instr = static_cast<InstrId>(i);
      feeds_.emplace_back(sources[i], sim_.spec(instr), cfg_.start_ns, cfg_.end_ns);
      market_due_[i] = feeds_[i].head_ns();
      for (std::uint64_t k = 0; k < 2; ++k) streams_.emplace_back(cfg_.seed, 100 + 2 * i + k);
      if (!sources[i].funding_file.empty()) sim::load_funding(sources[i].funding_file, instr, funding);
    }
    std::size_t mkt = first_due(market_due_, feeds_.size());
    if (market_due_[mkt] == kNever) throw std::runtime_error("replay: no market data in the requested interval");
    st.first_exch_ns = st.last_exch_ns = market_due_[mkt];

    std::stable_sort(funding.begin(), funding.end(), [](const auto& a, const auto& b) { return a.ts_ns < b.ts_ns; });
    auto next_funding = std::find_if(funding.begin(), funding.end(), [&](const auto& f) { return f.ts_ns >= st.first_exch_ns; });
    Nanos timer = cfg_.timer_interval > 0 ? (st.first_exch_ns / cfg_.timer_interval + 1) * cfg_.timer_interval : kNever;
    Nanos horizon = kNever;  // known once the market data is exhausted

    for (;;) {
      mkt = first_due(market_due_, feeds_.size());
      const Nanos t_market = market_due_[mkt];
      if (t_market == kNever && horizon == kNever) horizon = st.last_exch_ns + cfg_.drain_ns;
      const Nanos t_arrival = sim_.next_arrival_ns();
      const Nanos t_venue = std::min(t_market, t_arrival);

      const std::size_t stream = first_due(local_due_, streams_.size());
      const Nanos t_md = local_due_[stream];
      const Nanos t_client = sim_.next_client_event_ns();
      const Nanos t_funding = next_funding == funding.end() ? kNever : next_funding->ts_ns;
      const Nanos t_local = std::min({t_client, t_funding, t_md, timer});

      if (std::min(t_venue, t_local) > horizon) break;
      if (t_venue == kNever && t_local == kNever) break;
      if (t_venue <= t_local) {
        if (t_market <= t_arrival) feed_market(mkt, st);
        else sim_.advance(t_arrival);
      } else if (t_client == t_local) {
        sim_.deliver_next(engine_, t_local);
      } else if (t_funding == t_local) {
        engine_.on_funding(next_funding->instr, next_funding->rate, t_local);
        ++next_funding;
        ++st.fundings;
      } else if (t_md == t_local) {
        deliver_market_data(stream);
      } else {
        engine_.on_timer(t_local);
        timer += cfg_.timer_interval;
        ++st.timers;
      }
    }
    streams_.clear();  // before the mappings they point into
    feeds_.clear();
    return st;
  }

  // Paper trading: one live message (h.instr set, h.exch_ns = venue time) received at local time `now`,
  // expressed on the venue's clock as well as the caller can estimate it. The venue sees the message
  // first; then everything the client was due to learn by `now` is delivered, then the message itself,
  // then the timer. Between messages call poll_live from the idle loop. The engine's timer is driven
  // from here; the caller must not call on_timer as well.
  //
  // A request is admitted when a message later than its arrival comes in, so its acknowledgement shows
  // up after max(ack latency, feed latency + time to the next message). Reports keep their nominal
  // receive time unless that would make the engine's clock run backwards.
  void step_live(const MdMsg& m, Nanos now) {
    now = std::max(now, last_local_);
    sim_.on_market(m);
    deliver_due(now);
    engine_.on_md(m, now);
    live_timer(now);
  }
  void poll_live(Nanos now) {
    now = std::max(now, last_local_);
    sim_.advance(now - cfg_.live_settle_ns);
    deliver_due(now);
    live_timer(now);
  }

 private:
  struct Pending { const MdMsg* msg = nullptr; Nanos local_ns = 0; };
  struct Stream {
    Stream(std::uint64_t seed, std::uint64_t id) : rng(seed, id) {}
    sim::RingQueue<Pending> queue;
    Nanos last = 0;
    sim::Rng rng;
  };

  template <std::size_t N>
  static std::size_t first_due(const std::array<Nanos, N>& due, std::size_t n) {
    std::size_t best = 0;
    for (std::size_t i = 1; i < n; ++i) if (due[i] < due[best]) best = i;
    return best;
  }

  void feed_market(std::size_t i, ReplayStats& st) {
    const MdMsg* m = feeds_[i].head();
    sim_.on_market(*m, static_cast<InstrId>(i));
    const Nanos t = m->h.exch_ns;
    if (t < st.last_exch_ns) ++st.out_of_order;
    else st.last_exch_ns = t;

    const bool trade = m->h.type == MsgType::Trade;
    ++(trade ? st.trades : st.books);
    const std::size_t k = 2 * i + (trade ? 0 : 1);
    Stream& s = streams_[k];
    // Archived trades carry pub_ns == exch_ns. The max guards against a publish time before the event.
    const Nanos sent = std::max(m->h.pub_ns, t);
    s.last = std::max(s.last, sent + (trade ? cfg_.trade_latency : cfg_.book_latency).draw(s.rng));
    if (s.queue.empty()) local_due_[k] = s.last;
    s.queue.push_back({m, s.last});
    feeds_[i].advance();
    market_due_[i] = feeds_[i].head_ns();
  }

  void deliver_market_data(std::size_t k) {
    Stream& s = streams_[k];
    const Pending p = s.queue.front();
    s.queue.pop_front();
    local_due_[k] = s.queue.empty() ? sim::kNever : s.queue.front().local_ns;
    const auto instr = static_cast<InstrId>(k / 2);
    if (p.msg->h.instr == instr) {
      engine_.on_md(*p.msg, p.local_ns);
    } else {
      std::memcpy(static_cast<void*>(scratch_.get()), p.msg, p.msg->byte_size());
      scratch_->h.instr = instr;
      engine_.on_md(*scratch_, p.local_ns);
    }
  }

  void deliver_due(Nanos now) {
    while (sim_.deliver_next(engine_, now, last_local_)) {}
    last_local_ = now;
  }
  void live_timer(Nanos now) {
    if (cfg_.timer_interval == 0 || now < next_live_timer_) return;
    engine_.on_timer(now);
    next_live_timer_ = (now / cfg_.timer_interval + 1) * cfg_.timer_interval;
  }

  ReplayConfig cfg_;
  SimExchange& sim_;
  ITradingEngine& engine_;
  std::unique_ptr<MdMsg> scratch_;
  std::vector<sim::SymbolFeed> feeds_;
  std::vector<Stream> streams_;  // two per instrument: trades, books
  std::array<Nanos, kMaxInstruments> market_due_{};
  std::array<Nanos, 2 * kMaxInstruments> local_due_{};
  Nanos last_local_ = 0, next_live_timer_ = 0;
};

}  // namespace hft
