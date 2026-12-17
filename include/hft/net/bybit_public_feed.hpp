// Bybit v5 public market data: one connection, one thread, decoded straight into an SPSC ring.
//
// What the consumer can rely on:
//  - Per instrument, book messages arrive as Snapshot, Delta, Delta... with consecutive ids. Whenever
//    that chain breaks (sequence gap, full ring, lost connection, malformed input) the ring carries a
//    Disconnect message for the instrument first, then nothing but trades until a fresh Snapshot.
//  - Data is never dropped silently: each drop is counted AND announced by a Disconnect.
//  - pub_ns is the local wall clock right after the socket read that completed the message. Messages
//    that arrived in one read share it. It is raw local time: venue time = pub_ns + clock offset.
//  - exch_ns can step back slightly at a re-subscription, because the new snapshot may be older than
//    the last delta of the previous subscription.
#pragma once
#include <pthread.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "hft/core/config.hpp"
#include "hft/core/histogram.hpp"
#include "hft/core/spsc_ring.hpp"
#include "hft/md/bybit_simd.hpp"
#include "hft/net/backoff.hpp"
#include "hft/net/ws_client.hpp"

namespace hft::net {

struct PublicFeedConfig {
  std::string url = "wss://stream.bybit.com/v5/public/linear";
  int depth = 50;                 // 1 (10 ms), 50 (20 ms), 200 (100 ms) or 1000 (200 ms)
  int heartbeat_ms = 20'000;      // the venue recommends 20 s
  int silence_probe_ms = 3'000;   // no bytes for this long: send a ping to find out
  int silence_dead_ms = 8'000;    // still nothing: the connection is dead
  int snapshot_timeout_ms = 5'000;
  int backoff_min_ms = 250;
  int backoff_max_ms = 30'000;
  int stable_after_ms = 30'000;   // a session this long resets the back-off
  int cpu = -1;                   // pin the feed thread; -1 = do not pin
  bool spin = false;              // busy-poll the socket; only with a dedicated core
  std::string ca_file;

  static PublicFeedConfig from(const Config& c) {
    PublicFeedConfig f;
    auto i = [&c](const char* k, int d) { return static_cast<int>(c.integer(k, d)); };
    f.url = c.str("feed.url", f.url);
    f.depth = i("feed.depth", f.depth);
    f.heartbeat_ms = i("feed.heartbeat_ms", f.heartbeat_ms);
    f.silence_probe_ms = i("feed.silence_probe_ms", f.silence_probe_ms);
    f.silence_dead_ms = i("feed.silence_dead_ms", f.silence_dead_ms);
    f.snapshot_timeout_ms = i("feed.snapshot_timeout_ms", f.snapshot_timeout_ms);
    f.backoff_min_ms = i("feed.backoff_min_ms", f.backoff_min_ms);
    f.backoff_max_ms = i("feed.backoff_max_ms", f.backoff_max_ms);
    f.stable_after_ms = i("feed.stable_after_ms", f.stable_after_ms);
    f.cpu = i("feed.cpu", f.cpu);
    f.spin = c.flag("feed.spin", f.spin);
    f.validate();
    return f;
  }
  void validate() const {
    if (depth != 1 && depth != 50 && depth != 200 && depth != 1000) throw std::runtime_error("feed.depth must be 1, 50, 200 or 1000");
    if (heartbeat_ms <= 0 || silence_probe_ms <= 0 || silence_dead_ms <= silence_probe_ms || snapshot_timeout_ms <= 0 || backoff_min_ms <= 0 || backoff_max_ms < backoff_min_ms)
      throw std::runtime_error("inconsistent feed timing configuration");
  }
};

struct FeedStats {
  std::uint64_t messages = 0;        // WebSocket messages of any kind
  std::uint64_t bytes = 0;
  std::uint64_t snapshots = 0, deltas = 0, trades = 0;  // trades = prints, not messages
  std::uint64_t fast_path = 0;       // book messages decoded by the speculative SIMD path
  std::uint64_t parse_errors = 0;
  std::uint64_t gaps = 0;            // sequence gaps plus ring overruns
  std::uint64_t ring_full = 0;       // messages that found no free slot
  std::uint64_t duplicates = 0;      // deltas at or below the current id
  std::uint64_t dropped_unsynced = 0;  // deltas between a gap and the next snapshot
  std::uint64_t resubscribes = 0, reconnects = 0, connect_failures = 0;
  bool connected = false;
  bool synced = false;               // connected and every book has its snapshot
  Nanos last_recv_ns = 0;
};

class BybitPublicFeed {
 public:
  using RawTap = std::function<void(std::string_view payload, Nanos recv_ns)>;

  // `specs` are indexed by InstrId. `ring` must outlive the feed and have no other producer.
  BybitPublicFeed(PublicFeedConfig cfg, std::span<const InstrumentSpec> specs, SpscRing<MdMsg>& ring)
      : cfg_(std::move(cfg)),
        book_topic_("orderbook." + std::to_string(cfg_.depth) + "."),
        specs_(specs.begin(), specs.end()),
        ring_(ring),
        decoder_(specs_, book_topic_),
        ws_(ws_options(cfg_)),
        sym_(specs_.size()),
        all_((1u << specs_.size()) - 1) {
    cfg_.validate();
    if (specs_.empty() || specs_.size() > kMaxInstruments) throw std::runtime_error("feed needs 1.." + std::to_string(kMaxInstruments) + " instruments");
  }
  ~BybitPublicFeed() { stop(); }

  // Debug hook, called on the feed thread with every raw payload. Set before start().
  void set_raw_tap(RawTap tap) { tap_ = std::move(tap); }
  void start() { if (!thread_.joinable()) thread_ = std::jthread([this](const std::stop_token& st) { run(st); }); }
  void stop() {
    if (!thread_.joinable()) return;
    thread_.request_stop();
    thread_.join();
  }

  // The remaining members may be called from any thread.
  FeedStats stats() const {
    FeedStats s;
    s.messages = c_.messages.get(); s.bytes = c_.bytes.get(); s.snapshots = c_.snapshots.get(); s.deltas = c_.deltas.get();
    s.trades = c_.trades.get(); s.fast_path = c_.fast_path.get(); s.parse_errors = c_.parse_errors.get(); s.gaps = c_.gaps.get();
    s.ring_full = c_.ring_full.get(); s.duplicates = c_.duplicates.get(); s.dropped_unsynced = c_.dropped_unsynced.get();
    s.resubscribes = c_.resubscribes.get(); s.reconnects = c_.reconnects.get(); s.connect_failures = c_.connect_failures.get();
    s.connected = connected_.load(std::memory_order_acquire);
    s.synced = s.connected && synced_mask_.load(std::memory_order_acquire) == all_;
    s.last_recv_ns = last_recv_ns_.load(std::memory_order_relaxed);
    return s;
  }
  // Decode plus ring hand-off per message, in ns. Refreshed about four times a second.
  LatencyHistogram parse_latency() const {
    const std::lock_guard lock(shared_mu_);
    return shared_hist_;
  }
  std::string last_error() const {
    const std::lock_guard lock(shared_mu_);
    return last_error_;
  }

 private:
  // Written by the feed thread only, so a relaxed load/store pair suffices (no locked instruction).
  class Counter {
   public:
    void add(std::uint64_t n = 1) { v_.store(v_.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
    std::uint64_t get() const { return v_.load(std::memory_order_relaxed); }
   private:
    std::atomic<std::uint64_t> v_{0};
  };
  struct Counters {
    Counter messages, bytes, snapshots, deltas, trades, fast_path, parse_errors, gaps, ring_full, duplicates, dropped_unsynced,
        resubscribes, reconnects, connect_failures;
  };
  struct Sym {
    std::uint64_t last_u = 0;
    Nanos last_exch_ns = 0;
    Nanos snapshot_deadline = 0;  // monotonic; meaningful while unsynced
    bool synced = false;
  };

  static WsOptions ws_options(const PublicFeedConfig& c) {
    WsOptions o;
    o.ca_file = c.ca_file;
    return o;
  }

  void run(const std::stop_token& st) {
    if (cfg_.cpu >= 0) {
      cpu_set_t set;
      CPU_ZERO(&set);
      CPU_SET(static_cast<std::size_t>(cfg_.cpu), &set);
      if (::pthread_setaffinity_np(::pthread_self(), sizeof set, &set) != 0) set_error("cannot pin the feed thread to cpu " + std::to_string(cfg_.cpu));
    }
    Backoff backoff(cfg_.backoff_min_ms, cfg_.backoff_max_ms, static_cast<std::uint64_t>(wall_now()));
    while (!st.stop_requested()) {
      const Nanos t0 = mono_now();
      try {
        session(st);
      } catch (const std::exception& e) {
        set_error(e.what());
        if (!connected_.load(std::memory_order_relaxed)) c_.connect_failures.add();
      }
      ws_.abort();
      if (connected_.exchange(false, std::memory_order_acq_rel)) invalidate(all_);
      share_histogram();
      if (st.stop_requested()) break;
      if (mono_now() - t0 > cfg_.stable_after_ms * kMilli) backoff.reset();
      // Keep offering the Disconnect notices in case the ring was full when the link dropped.
      for (int left = backoff.next_ms(); left > 0 && sleep_unless_stopped(st, std::min(left, 10)); left -= 10) flush_notices();
      c_.reconnects.add();
    }
    flush_notices();
  }

  // Returns normally only when stopping; every fault leaves through an exception.
  void session(const std::stop_token& st) {
    ws_.connect(cfg_.url);
    std::string sub = "{\"op\":\"subscribe\",\"req_id\":\"all\",\"args\":[";
    const Nanos now = mono_now();
    for (std::size_t i = 0; i < specs_.size(); ++i) {
      sub += (i ? ",\"" : "\"") + book_topic_ + specs_[i].symbol + "\",\"publicTrade." + specs_[i].symbol + "\"";
      sym_[i].synced = false;
      sym_[i].snapshot_deadline = now + cfg_.snapshot_timeout_ms * kMilli;
    }
    sub += "]}";
    synced_mask_.store(0, std::memory_order_release);
    resubscribe_ = 0;  // the subscription just sent covers everything
    if (!ws_.send_text(sub)) throw NetError("subscribe failed: " + ws_.error());
    connected_.store(true, std::memory_order_release);
    next_ping_ = now + cfg_.heartbeat_ms * kMilli;
    probing_ = false;
    WsMessage m;
    for (unsigned n = 0; !st.stop_requested(); ++n) {
      const WsPoll r = ws_.poll(m, cfg_.spin ? 0 : 50);
      if (r == WsPoll::Message) on_message(m);
      else if (r == WsPoll::Closed) throw NetError(ws_.error());
      if (r == WsPoll::Timeout || (n & 63) == 0) housekeeping();
    }
    ws_.close(1000, 200);
  }

  void on_message(const WsMessage& m) {
    c_.messages.add();
    c_.bytes.add(m.payload.size());
    last_recv_ns_.store(m.recv_ns, std::memory_order_relaxed);
    if (tap_) tap_(m.payload, m.recv_ns);
    if (is_control(m.payload)) {
      if (refused(m.payload)) throw NetError("request rejected by the venue: " + std::string(m.payload.substr(0, 200)));
      return;
    }
    if (notices_ != 0 && !flush_notices()) { c_.ring_full.add(); return; }  // still no room; loss already recorded
    const std::uint64_t t0 = tsc_now();
    const ParseStatus status = is_trade(m.payload) ? on_trades(m) : on_book(m);
    hist_.record(static_cast<std::uint64_t>(TscScale::to_ns(tsc_now() - t0)));
    if (status == ParseStatus::Malformed || status == ParseStatus::Overflow) {
      // Unknown content cannot be attributed to one instrument. Start over rather than guess.
      c_.parse_errors.add();
      throw NetError((status == ParseStatus::Overflow ? "value out of range in: " : "malformed message: ") + std::string(m.payload.substr(0, 160)));
    }
  }

  // Replies to our own requests carry no topic. They bypass the strict market data scanner: its
  // no-whitespace grammar is right for prices, but an oddly formatted pong must not cost us the feed.
  static bool is_control(std::string_view p) {
    return !p.starts_with("{\"topic\":") && p.find("\"topic\"") == std::string_view::npos;
  }
  static bool refused(std::string_view p) {
    const auto k = p.find("\"success\"");
    if (k == std::string_view::npos) return false;
    const auto v = p.find_first_not_of(" \t:", k + 9);
    return v != std::string_view::npos && p[v] == 'f';
  }

  static bool is_trade(std::string_view p) {
    if (p.starts_with("{\"topic\":\"orderbook.")) return false;
    return p.substr(0, 512).find("\"publicTrade.") != std::string_view::npos;
  }

  // One message may hold up to 1024 prints, each of which needs its own slot: decode into a private
  // scratch message and copy the 40 used bytes.
  ParseStatus on_trades(const WsMessage& m) {
    return decoder_.decode(m.payload, m.recv_ns, scratch_, [this](const MdMsg& t) {
      MdMsg* slot = ring_.try_claim();
      if (!slot || notices_ != 0) { overrun(); return; }
      std::memcpy(static_cast<void*>(slot), &t, t.byte_size());
      ring_.publish();
      c_.trades.add();
    });
  }

  // Book messages are decoded in place in the claimed slot, which is published only if it extends the
  // chain of consecutive ids.
  ParseStatus on_book(const WsMessage& m) {
    MdMsg* slot = ring_.try_claim();
    if (!slot) { overrun(); return ParseStatus::Ok; }
    const std::uint64_t fast = decoder_.speculative_hits();
    std::uint32_t gap = 0;
    bool is_book = true;
    const ParseStatus status = decoder_.decode(m.payload, m.recv_ns, *slot, [&](const MdMsg& b) {
      if (!b.is_book()) { is_book = false; return; }
      Sym& s = sym_[b.h.instr];
      if (b.h.type == MsgType::Snapshot) {
        c_.snapshots.add();
        s.synced = true;
        synced_mask_.store(synced_mask_.load(std::memory_order_relaxed) | (1u << b.h.instr), std::memory_order_release);
      } else {
        c_.deltas.add();
        if (!s.synced) { c_.dropped_unsynced.add(); return; }
        if (b.h.seq <= s.last_u) { c_.duplicates.add(); return; }
        if (b.h.seq != s.last_u + 1) { gap = 1u << b.h.instr; return; }
      }
      s.last_u = b.h.seq;
      s.last_exch_ns = b.h.exch_ns;
      ring_.publish();
    });
    if (decoder_.speculative_hits() != fast) c_.fast_path.add();
    if (!is_book) return ParseStatus::Malformed;
    if (gap) {
      c_.gaps.add();
      invalidate(gap);
      request_snapshots(gap);
    }
    return status;
  }

  void overrun() {
    c_.ring_full.add();
    if (resubscribe_ != all_) c_.gaps.add();
    invalidate(all_);
    resubscribe_ = all_;  // done from housekeeping() once the consumer has caught up
  }

  // Marks books unusable and queues a Disconnect notice for each.
  void invalidate(std::uint32_t mask) {
    notices_ |= mask;
    for (std::size_t i = 0; i < sym_.size(); ++i) if (mask >> i & 1) sym_[i].synced = false;
    synced_mask_.store(synced_mask_.load(std::memory_order_relaxed) & ~mask, std::memory_order_release);
    flush_notices();
  }
  // True when no notice is pending any more. Nothing else is published while one is.
  bool flush_notices() {
    for (std::size_t i = 0; notices_ != 0 && i < sym_.size(); ++i) {
      if (!(notices_ >> i & 1)) continue;
      MdMsg* slot = ring_.try_claim();
      if (!slot) return false;
      slot->h = {sym_[i].last_exch_ns, wall_now(), sym_[i].last_u, 0, 0, MsgType::Disconnect, static_cast<InstrId>(i), 0, 0};
      ring_.publish();
      notices_ &= ~(1u << i);
    }
    return notices_ == 0;
  }

  // The venue answers a fresh subscription with a snapshot followed by consecutive deltas.
  void request_snapshots(std::uint32_t mask) {
    std::string args;
    const Nanos deadline = mono_now() + cfg_.snapshot_timeout_ms * kMilli;
    for (std::size_t i = 0; i < sym_.size(); ++i) {
      if (!(mask >> i & 1)) continue;
      args += (args.empty() ? "\"" : ",\"") + book_topic_ + specs_[i].symbol + "\"";
      sym_[i].snapshot_deadline = deadline;
      c_.resubscribes.add();
    }
    if (!ws_.send_text("{\"op\":\"unsubscribe\",\"req_id\":\"gap\",\"args\":[" + args + "]}") ||
        !ws_.send_text("{\"op\":\"subscribe\",\"req_id\":\"gap\",\"args\":[" + args + "]}"))
      throw NetError("re-subscribe failed: " + ws_.error());
  }

  void housekeeping() {
    const Nanos now = mono_now();
    if (resubscribe_ != 0 && flush_notices() && ring_.size_approx() < ring_.capacity() / 2) {
      request_snapshots(resubscribe_);
      resubscribe_ = 0;
    }
    const Nanos silent = now - ws_.last_rx_mono();
    if (silent > cfg_.silence_dead_ms * kMilli) throw NetError("no data for " + std::to_string(silent / kMilli) + " ms");
    if (silent < cfg_.silence_probe_ms * kMilli) probing_ = false;
    if (now >= next_ping_ || (silent > cfg_.silence_probe_ms * kMilli && !probing_)) {
      if (!ws_.send_text("{\"op\":\"ping\",\"req_id\":\"hb\"}")) throw NetError("heartbeat failed: " + ws_.error());
      next_ping_ = now + cfg_.heartbeat_ms * kMilli;
      probing_ = silent > cfg_.silence_probe_ms * kMilli;
    }
    for (std::size_t i = 0; i < sym_.size(); ++i)
      if (!sym_[i].synced && resubscribe_ == 0 && now > sym_[i].snapshot_deadline) throw NetError("no snapshot for " + specs_[i].symbol);
    if (now - last_share_ > 250 * kMilli) share_histogram();
  }

  void share_histogram() {
    const std::unique_lock lock(shared_mu_, std::try_to_lock);  // never wait for a reader
    if (!lock.owns_lock()) return;
    shared_hist_ = hist_;
    last_share_ = mono_now();
  }
  void set_error(std::string e) {
    const std::lock_guard lock(shared_mu_);
    last_error_ = std::move(e);
  }

  PublicFeedConfig cfg_;
  std::string book_topic_;
  std::vector<InstrumentSpec> specs_;
  SpscRing<MdMsg>& ring_;
  BybitDecoder decoder_;
  WsClient ws_;
  std::vector<Sym> sym_;
  const std::uint32_t all_;         // one bit per instrument
  std::uint32_t notices_ = 0;       // instruments whose Disconnect is not in the ring yet
  std::uint32_t resubscribe_ = 0;   // instruments waiting for a re-subscription after an overrun
  Nanos next_ping_ = 0, last_share_ = 0;
  bool probing_ = false;
  MdMsg scratch_{};
  LatencyHistogram hist_;
  RawTap tap_;

  Counters c_;
  std::atomic<bool> connected_{false};
  std::atomic<std::uint32_t> synced_mask_{0};
  std::atomic<Nanos> last_recv_ns_{0};
  mutable std::mutex shared_mu_;
  LatencyHistogram shared_hist_;
  std::string last_error_;
  std::jthread thread_;  // last member: joined before anything it uses is destroyed
};

}  // namespace hft::net
