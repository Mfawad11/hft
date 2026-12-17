// Bybit v5 order entry behind IOrderGateway.
//
// Connections and threads
//  - trade socket:   orders and cancels, written directly by the engine thread (no hand-off, no queue)
//  - private socket: order and execution streams
//  - I/O thread:     reads both sockets, keeps them alive, reconnects
//  - REST thread:    cancel-all and account queries; works even while the sockets are down, because a
//                    kill switch must not depend on them
// Results travel back through SPSC rings and are delivered on the engine thread by poll(), so the
// engine stays single threaded.
//
// After a disconnect the gateway fetches the executions it missed from the trade history before it
// reports itself connected. Fills may therefore be delivered twice (same exec_id). The engine must
// still call request_account() after every on_gateway_state(true): orders that were cancelled or never
// arrived leave no execution behind.
#pragma once
#include <poll.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "hft/core/config.hpp"
#include "hft/core/spsc_ring.hpp"
#include "hft/net/backoff.hpp"
#include "hft/net/bybit_codec.hpp"
#include "hft/net/live_gate.hpp"
#include "hft/net/ws_client.hpp"

namespace hft::net {

struct OrderGatewayConfig {
  // An order that reaches the venue later than this after its timestamp is refused there. This is
  // the protection against a stalled connection delivering stale orders, so keep it short.
  int order_window_ms = 1'000;
  int cancel_window_ms = 5'000;  // a late cancel is still welcome
  int heartbeat_ms = 20'000;
  int silence_probe_ms = 5'000;
  int silence_dead_ms = 10'000;
  int connect_timeout_ms = 5'000;
  int write_timeout_ms = 50;     // how long the engine thread may be held by a full send buffer
  int rest_timeout_ms = 3'000;
  int backoff_min_ms = 250;
  int backoff_max_ms = 15'000;
  int backfill_overlap_ms = 10'000;
  std::string settle_coin = "USDT";
  std::string ca_file;

  static OrderGatewayConfig from(const Config& c) {
    OrderGatewayConfig g;
    auto i = [&c](const char* k, int d) { return static_cast<int>(c.integer(k, d)); };
    g.order_window_ms = i("venue.order_window_ms", g.order_window_ms);
    g.cancel_window_ms = i("venue.cancel_window_ms", g.cancel_window_ms);
    g.heartbeat_ms = i("venue.heartbeat_ms", g.heartbeat_ms);
    g.silence_probe_ms = i("venue.silence_probe_ms", g.silence_probe_ms);
    g.silence_dead_ms = i("venue.silence_dead_ms", g.silence_dead_ms);
    g.connect_timeout_ms = i("venue.connect_timeout_ms", g.connect_timeout_ms);
    g.write_timeout_ms = i("venue.write_timeout_ms", g.write_timeout_ms);
    g.rest_timeout_ms = i("venue.rest_timeout_ms", g.rest_timeout_ms);
    g.backoff_min_ms = i("venue.backoff_min_ms", g.backoff_min_ms);
    g.backoff_max_ms = i("venue.backoff_max_ms", g.backoff_max_ms);
    g.settle_coin = c.str("venue.settle_coin", g.settle_coin);
    if (g.order_window_ms <= 0 || g.cancel_window_ms <= 0 || g.heartbeat_ms <= 0 || g.silence_probe_ms <= 0 || g.silence_dead_ms <= g.silence_probe_ms)
      throw std::runtime_error("inconsistent venue timing configuration");
    return g;
  }
};

struct GatewayStats {
  std::uint64_t orders_sent = 0, cancels_sent = 0, refused_locally = 0;
  std::uint64_t ambiguous_replies = 0;   // create replies that leave the order's fate open
  std::uint64_t foreign_executions = 0;  // fills we did not order
  std::uint64_t backfilled = 0;          // executions recovered after a reconnect (including repeats)
  std::uint64_t reconnects = 0, rest_errors = 0;
  std::int64_t rate_limit_remaining = -1;  // order requests left in the current second, as last told
};

class BybitOrderGateway final : public IOrderGateway {
 public:
  BybitOrderGateway(OrderEntryEndpoints ep, Credentials cred, std::span<const InstrumentSpec> specs, OrderGatewayConfig cfg = {})
      : ep_(std::move(ep)), cred_(std::move(cred)), cfg_(std::move(cfg)), codec_(specs), events_(4096), accounts_(4),
        rest_(ep_.rest(), &cred_, cfg_.rest_timeout_ms), io_rest_(ep_.rest(), &cred_, cfg_.rest_timeout_ms) {
    if (specs.empty() || specs.size() > kMaxInstruments) throw std::runtime_error("gateway needs 1.." + std::to_string(kMaxInstruments) + " instruments");
  }
  ~BybitOrderGateway() override { stop(); }

  // backfill_since_ns (venue time): also fetch executions from before this process started, e.g. since
  // the last one in the journal of a crashed run. 0 = only what happens from now on.
  void start(Nanos backfill_since_ns = 0) {
    if (io_.joinable()) return;
    history_floor_ms_ = last_exec_ms_ = backfill_since_ns / kMilli;
    rest_thread_ = std::jthread([this](const std::stop_token& st) { rest_loop(st); });
    io_ = std::jthread([this](const std::stop_token& st) { io_loop(st); });
  }
  // Closes the connections. Does NOT cancel orders: call cancel_all() and wait for the reports first.
  void stop() {
    if (io_.joinable()) { io_.request_stop(); io_.join(); }
    if (rest_thread_.joinable()) { rest_thread_.request_stop(); rest_thread_.join(); }
    connected_.store(false, std::memory_order_release);
  }

  // Engine thread: delivers everything received since the last call. Returns the number of callbacks.
  std::size_t poll(IExecListener& l) {
    std::size_t n = 0;
    for (Event* e; (e = events_.front()) != nullptr; ++n) {
      const Event ev = *e;  // copy: the callback may send orders, and must not pin the slot
      events_.pop();
      if (ev.kind == Event::Kind::Exec) l.on_exec(ev.report);
      else l.on_gateway_state(ev.kind == Event::Kind::Up, ev.ns);
    }
    for (AccountSnapshot* s; (s = accounts_.front()) != nullptr; ++n) {
      l.on_account(*s);
      accounts_.pop();
    }
    return n;
  }

  // --- IOrderGateway, engine thread only ------------------------------------------------------------
  bool send(const OrderRequest& o, Nanos now) override {
    if (!connected_.load(std::memory_order_acquire)) return false;
    const Nanos venue_now = now + offset_ns_.load(std::memory_order_relaxed);
    if (o.instr >= codec_.instruments() || !ep_.permits(codec_.spec(o.instr).notional(o.px, o.qty), o.reduce_only, venue_now)) { s_.refused_locally.fetch_add(1, std::memory_order_relaxed); return false; }
    char buf[640];
    const std::string_view msg = build_create(buf, sizeof buf, o, codec_.spec(o.instr), venue_now / kMilli, cfg_.order_window_ms);
    if (msg.empty()) { s_.refused_locally.fetch_add(1, std::memory_order_relaxed); return false; }
    if (!write(msg)) return false;
    s_.orders_sent.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  bool cancel(OrderId id, InstrId instr, Nanos now) override {
    if (!connected_.load(std::memory_order_acquire) || instr >= codec_.instruments() || id == 0) return false;
    char buf[512];
    const Nanos venue_now = now + offset_ns_.load(std::memory_order_relaxed);
    const std::string_view msg = build_cancel(buf, sizeof buf, id, instr, codec_.spec(instr), ++cancel_seq_, venue_now / kMilli, cfg_.cancel_window_ms);
    if (msg.empty() || !write(msg)) return false;
    s_.cancels_sent.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  // Cancels every open order on our instruments through REST, independent of the sockets.
  bool cancel_all(Nanos) override { return enqueue(Job::CancelAll); }
  bool request_account(Nanos) override { return enqueue(Job::Account); }
  bool connected() const override { return connected_.load(std::memory_order_acquire); }

  // --- any thread -----------------------------------------------------------------------------------
  // venue time - local time. Must be set (and refreshed) by the owner: request timestamps rely on it.
  void set_clock_offset(Nanos offset_ns) {
    offset_ns_.store(offset_ns, std::memory_order_relaxed);
    rest_.set_clock_offset(offset_ns);
    io_rest_.set_clock_offset(offset_ns);
  }
  GatewayStats stats() const {
    auto g = [](const auto& a) { return a.load(std::memory_order_relaxed); };
    return {g(s_.orders_sent), g(s_.cancels_sent), g(s_.refused_locally), g(s_.ambiguous_replies), g(s_.foreign_executions),
            g(s_.backfilled), g(s_.reconnects), g(s_.rest_errors), g(s_.rate_limit_remaining)};
  }
  std::string last_error() const {
    const std::lock_guard lock(error_mu_);
    return last_error_;
  }

 private:
  struct Event {
    enum class Kind : std::uint8_t { Exec, Up, Down } kind = Kind::Exec;
    ExecReport report;
    Nanos ns = 0;
  };
  enum class Job : std::uint8_t { CancelAll, Account };
  struct Counters {
    std::atomic<std::uint64_t> orders_sent{0}, cancels_sent{0}, refused_locally{0}, ambiguous_replies{0}, foreign_executions{0}, backfilled{0}, reconnects{0}, rest_errors{0};
    std::atomic<std::int64_t> rate_limit_remaining{-1};
  };

  bool write(std::string_view msg) {
    const std::lock_guard lock(trade_mu_);  // contended only while the I/O thread is inside a short read
    return trade_ && trade_->send_text(msg);
  }
  bool enqueue(Job j) {
    {
      const std::lock_guard lock(jobs_mu_);
      if (!rest_thread_.joinable()) return false;
      for (const Job q : jobs_) if (q == j) return true;  // the queued one has not started, so it covers us
      jobs_.push_back(j);
    }
    jobs_cv_.notify_one();
    return true;
  }

  // Never drops: an execution report is money. If the engine stalls, the socket back-pressures.
  void push(const Event& e, const std::stop_token& st) {
    Event* slot;
    while (!(slot = events_.try_claim())) {
      if (st.stop_requested()) return;
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    *slot = e;
    events_.publish();
  }
  void push_exec(const ExecReport& r, const std::stop_token& st) { push({Event::Kind::Exec, r, r.recv_ns}, st); }

  void set_error(std::string_view e) {
    const std::lock_guard lock(error_mu_);
    last_error_ = cred_.redact(e);
  }
  Nanos venue_now() const { return wall_now() + offset_ns_.load(std::memory_order_relaxed); }

  // --- I/O thread -----------------------------------------------------------------------------------
  void io_loop(const std::stop_token& st) {
    Backoff backoff(cfg_.backoff_min_ms, cfg_.backoff_max_ms, static_cast<std::uint64_t>(wall_now()));
    while (!st.stop_requested()) {
      try {
        session(st, backoff);
      } catch (const std::exception& e) {
        set_error(e.what());
      }
      const bool was_up = connected_.exchange(false, std::memory_order_acq_rel);
      {
        const std::lock_guard lock(trade_mu_);
        trade_.reset();
      }
      private_.reset();
      if (was_up) push({Event::Kind::Down, {}, wall_now()}, st);
      if (st.stop_requested()) return;
      s_.reconnects.fetch_add(1, std::memory_order_relaxed);
      sleep_unless_stopped(st, backoff.next_ms());
    }
  }

  std::unique_ptr<WsClient> open_authenticated(const std::string& url, const std::stop_token& st) {
    WsOptions o;
    o.connect_timeout_ms = cfg_.connect_timeout_ms;
    o.write_timeout_ms = cfg_.write_timeout_ms;
    o.ca_file = cfg_.ca_file;
    auto ws = std::make_unique<WsClient>(std::move(o));
    ws->connect(url);
    std::string auth = build_auth(cred_, venue_now() / kMilli + 5'000);
    const bool sent = ws->send_text(auth);
    OPENSSL_cleanse(auth.data(), auth.size());
    if (!sent) throw NetError("auth not sent: " + ws->error());
    await_reply(*ws, "auth", st);
    return ws;
  }
  // Waits for the answer to a control request. Both reply dialects are accepted: {"success":true}
  // on the private stream, {"retCode":0} on the trade socket.
  void await_reply(WsClient& ws, std::string_view op, const std::stop_token& st) {
    const Nanos deadline = mono_now() + cfg_.connect_timeout_ms * kMilli;
    WsMessage m;
    while (!st.stop_requested() && mono_now() < deadline) {
      const WsPoll r = ws.poll(m, 50);
      if (r == WsPoll::Closed) throw NetError(std::string(op) + ": " + ws.error());
      if (r != WsPoll::Message) continue;
      detail::dom::element doc;
      if (parser_.parse(m.payload.data(), m.payload.size()).get(doc)) throw NetError("unparseable reply to " + std::string(op));
      if (detail::jstr(doc, "op") != op) { on_private(doc, m.recv_ns, st); continue; }
      std::int64_t code = -1;
      if (detail::jbool(doc, "success") || (detail::jint(doc, "retCode", code) && code == 0)) return;
      const std::string_view msg = detail::jstr(doc, "ret_msg").empty() ? detail::jstr(doc, "retMsg") : detail::jstr(doc, "ret_msg");
      throw NetError(std::string(op) + " refused by the venue: " + std::string(msg));
    }
    throw NetError(std::string(op) + ": no reply");
  }

  void session(const std::stop_token& st, Backoff& backoff) {
    private_ = open_authenticated(ep_.private_ws(), st);
    if (!private_->send_text("{\"op\":\"subscribe\",\"args\":[\"order.linear\",\"execution.linear\"]}")) throw NetError("subscribe not sent: " + private_->error());
    await_reply(*private_, "subscribe", st);
    auto trade = open_authenticated(ep_.trade_ws(), st);
    const int trade_fd = trade->fd();
    {
      const std::lock_guard lock(trade_mu_);
      trade_ = std::move(trade);
    }
    // Subscribed first, then the history: together with the overlap nothing can fall in between.
    if (history_floor_ms_ > 0) backfill(st);
    else history_floor_ms_ = last_exec_ms_ = venue_now() / kMilli;
    if (st.stop_requested()) return;
    connected_.store(true, std::memory_order_release);
    push({Event::Kind::Up, {}, wall_now()}, st);

    const Nanos up_since = mono_now();
    KeepAlive trade_alive(up_since, cfg_), private_alive(up_since, cfg_);
    WsMessage m;
    while (!st.stop_requested()) {
      while (true) {
        WsPoll r;
        {
          const std::lock_guard lock(trade_mu_);
          r = trade_->poll(m, 0);
          if (r == WsPoll::Closed) throw NetError("trade socket: " + trade_->error());
        }
        if (r != WsPoll::Message) break;
        on_trade(parse(m), m.recv_ns, st);  // the payload belongs to the read side, so no lock is needed here
      }
      while (true) {
        const WsPoll r = private_->poll(m, 0);
        if (r == WsPoll::Closed) throw NetError("private socket: " + private_->error());
        if (r != WsPoll::Message) break;
        on_private(parse(m), m.recv_ns, st);
      }
      const Nanos now = mono_now();
      {
        const std::lock_guard lock(trade_mu_);
        trade_alive.check(*trade_, now, "trade socket");
      }
      private_alive.check(*private_, now, "private socket");
      if (now - up_since > 30 * kSecond) backoff.reset();
      pollfd fds[2] = {{trade_fd, POLLIN, 0}, {private_->fd(), POLLIN, 0}};
      ::poll(fds, 2, 50);
    }
    {
      const std::lock_guard lock(trade_mu_);
      trade_->close(1000, 200);
    }
    private_->close(1000, 200);
  }

  struct KeepAlive {
    KeepAlive(Nanos now, const OrderGatewayConfig& c) : next_ping(now + c.heartbeat_ms * kMilli), cfg(c) {}
    void check(WsClient& ws, Nanos now, const char* what) {
      const Nanos silent = now - ws.last_rx_mono();
      const bool quiet = silent > cfg.silence_probe_ms * kMilli;
      if (!quiet) probing_since = 0;
      // Order sockets are legitimately quiet for long, so silence counts only after an unanswered ping.
      if (probing_since && now - probing_since > (cfg.silence_dead_ms - cfg.silence_probe_ms) * kMilli)
        throw NetError(std::string(what) + ": no answer to ping");
      if (now >= next_ping || (quiet && !probing_since)) {
        if (!ws.send_text("{\"op\":\"ping\"}")) throw NetError(std::string(what) + ": " + ws.error());
        next_ping = now + cfg.heartbeat_ms * kMilli;
        if (!probing_since) probing_since = now;
      }
    }
    Nanos next_ping;
    Nanos probing_since = 0;
    const OrderGatewayConfig& cfg;
  };

  detail::dom::element parse(const WsMessage& m) {
    detail::dom::element doc;
    if (parser_.parse(m.payload.data(), m.payload.size()).get(doc)) throw NetError("unparseable message from the venue");
    return doc;
  }

  void on_trade(const detail::dom::element& doc, Nanos recv_ns, const std::stop_token& st) {
    const std::string_view op = detail::jstr(doc, "op");
    if (op != "order.create" && op != "order.cancel") return;  // pong
    std::int64_t code = -1;
    RequestId req;
    if (!detail::jint(doc, "retCode", code) || !parse_request_id(detail::jstr(doc, "reqId"), req)) throw NetError("order reply without retCode or reqId");
    detail::dom::element header;
    if (std::int64_t left; doc["header"].get(header) == simdjson::SUCCESS && op == "order.create" && detail::jint(header, "X-Bapi-Limit-Status", left))
      s_.rate_limit_remaining.store(left, std::memory_order_relaxed);
    const Verdict v = classify_create(code);
    if (v == Verdict::Accepted) return;  // accepted is not live yet: the order stream will tell
    set_error("order request refused, code " + std::to_string(code) + ": " + std::string(detail::jstr(doc, "retMsg")));
    ExecReport r;
    r.id = req.id;
    r.instr = req.instr;
    r.side = req.side;
    r.reason = reason_from_code(code);
    r.exch_ns = recv_ns + offset_ns_.load(std::memory_order_relaxed);
    r.recv_ns = recv_ns;
    if (req.is_cancel) {
      r.type = ExecType::CancelReject;
    } else if (v == Verdict::Refused) {
      r.type = ExecType::Reject;
    } else {
      s_.ambiguous_replies.fetch_add(1, std::memory_order_relaxed);
      return;  // stays pending; the order manager's timeout leads to reconciliation
    }
    push_exec(r, st);
    if (code == 10019) throw NetError("trade service is restarting");  // reconnecting routes us to a healthy one
  }

  void on_private(const detail::dom::element& doc, Nanos recv_ns, const std::stop_token& st) {
    const std::string_view topic = detail::jstr(doc, "topic");
    const bool exec = topic.starts_with("execution");
    if (!exec && !topic.starts_with("order")) return;  // pong, subscription replies
    detail::dom::array data;
    if (doc["data"].get_array().get(data)) throw NetError("private message without data");
    for (const auto e : data) {
      ExecReport r;
      switch (exec ? codec_.execution(e, recv_ns, r) : codec_.order(e, recv_ns, r)) {
        case Entry::Report:
          if (r.type == ExecType::Fill) note_execution(r);
          push_exec(r, st);
          break;
        case Entry::Bad:
          // Guessing about money is not an option: drop the session, recover through the history.
          throw NetError("private " + std::string(topic) + " entry not understood: " + simdjson::minify(e).substr(0, 300));
        case Entry::Foreign:
        case Entry::Skip: break;
      }
    }
  }
  void note_execution(const ExecReport& r) {
    last_exec_ms_ = std::max(last_exec_ms_, r.exch_ns / kMilli);
    if (r.id == 0) s_.foreign_executions.fetch_add(1, std::memory_order_relaxed);
  }

  // Re-reads the trade history from the last known execution (minus an overlap), oldest first. Never
  // reaches back before the floor: fills of an earlier run are already in the account snapshot and
  // would otherwise look new to an engine that has never seen their exec_id.
  void backfill(const std::stop_token& st) {
    const std::int64_t from = std::max(history_floor_ms_, last_exec_ms_ - cfg_.backfill_overlap_ms);
    const std::string base = "category=linear&settleCoin=" + cfg_.settle_coin + "&startTime=" + std::to_string(from) + "&limit=100";
    std::vector<ExecReport> missed;
    std::string cursor;
    for (int page = 0;; ++page) {
      if (page == 100) throw NetError("execution history does not end");
      Nanos t;
      const auto res = io_rest_.signed_get("/v5/execution/list", base + (cursor.empty() ? "" : "&cursor=" + cursor), t);
      detail::dom::array list;
      if (res["list"].get_array().get(list)) throw NetError("execution history without list");
      const Nanos recv = wall_now();
      for (const auto e : list) {
        ExecReport r;
        const Entry k = codec_.execution(e, recv, r);
        if (k == Entry::Bad) throw NetError("execution history entry not understood");
        if (k == Entry::Report) missed.push_back(r);
      }
      cursor = std::string(detail::jstr(res, "nextPageCursor"));
      if (cursor.empty() || list.size() == 0) break;
    }
    std::stable_sort(missed.begin(), missed.end(), [](const ExecReport& a, const ExecReport& b) {
      return a.exch_ns != b.exch_ns ? a.exch_ns < b.exch_ns : a.cum_qty < b.cum_qty;
    });
    for (const ExecReport& r : missed) {
      note_execution(r);
      push_exec(r, st);
    }
    s_.backfilled.fetch_add(missed.size(), std::memory_order_relaxed);
  }

  // --- REST thread ---------------------------------------------------------------------------------
  void rest_loop(const std::stop_token& st) {
    while (true) {
      Job j;
      {
        std::unique_lock lock(jobs_mu_);
        if (!jobs_cv_.wait(lock, st, [this] { return !jobs_.empty(); })) return;
        j = jobs_.front();
        jobs_.pop_front();
      }
      if (j == Job::CancelAll) run_cancel_all(st);
      else run_account(st);
    }
  }
  void run_cancel_all(const std::stop_token& st) {
    for (std::size_t i = 0; i < codec_.instruments(); ++i) {
      for (int attempt = 0; attempt < 5; ++attempt) {
        try {
          Nanos t;
          rest_.signed_post("/v5/order/cancel-all", "{\"category\":\"linear\",\"symbol\":\"" + codec_.spec(i).symbol + "\"}", t);
          break;
        } catch (const std::exception& e) {
          s_.rest_errors.fetch_add(1, std::memory_order_relaxed);
          set_error(std::string("cancel-all ") + codec_.spec(i).symbol + ": " + e.what());
          if (!sleep_unless_stopped(st, 100 << attempt)) return;
        }
      }
    }
  }
  void run_account(const std::stop_token& st) {
    AccountSnapshot* slot = accounts_.try_claim();
    while (!slot && sleep_unless_stopped(st, 1)) slot = accounts_.try_claim();
    if (!slot) return;
    *slot = {};
    for (int attempt = 0; attempt < 5 && !slot->complete; ++attempt) {
      if (attempt && !sleep_unless_stopped(st, 50 << attempt)) break;
      try {
        slot->complete = read_account(*slot);
      } catch (const std::exception& e) {
        s_.rest_errors.fetch_add(1, std::memory_order_relaxed);
        set_error(std::string("account query: ") + e.what());
      }
    }
    slot->recv_ns = wall_now();
    accounts_.publish();  // also when incomplete: the engine must learn that the query failed
  }

  struct Positions {
    std::array<Lots, kMaxInstruments> qty{};
    std::array<std::int64_t, kMaxInstruments> seq{};
    Nanos venue_ns = 0;
    bool operator==(const Positions& o) const { return qty == o.qty && seq == o.seq; }
  };
  // Positions and open orders come from separate requests. Reading positions before and after the
  // orders, and accepting only if neither size nor sequence number moved, makes the two consistent.
  bool read_account(AccountSnapshot& out) {
    const Positions before = read_positions();
    out.n_open = 0;
    std::string cursor;
    for (int page = 0; page < 20; ++page) {
      Nanos t;
      const auto res = rest_.signed_get("/v5/order/realtime", "category=linear&settleCoin=" + cfg_.settle_coin + "&openOnly=0&limit=50" + (cursor.empty() ? "" : "&cursor=" + cursor), t);
      detail::dom::array list;
      if (res["list"].get_array().get(list)) throw NetError("open orders without list");
      for (const auto e : list) {
        OpenOrderInfo o;
        const Entry k = codec_.open_order(e, o);
        if (k == Entry::Foreign) continue;
        if (k == Entry::Bad) throw NetError("open order on our instrument that we did not place or cannot read; cancel it by hand");
        if (out.n_open == AccountSnapshot::kMaxOpen) throw NetError("more open orders than a snapshot can hold");
        out.open[out.n_open++] = o;
      }
      cursor = std::string(detail::jstr(res, "nextPageCursor"));
      if (cursor.empty() || list.size() == 0) {
        const Positions after = read_positions();
        if (!(before == after)) { set_error("account query: position moved while reading, retrying"); return false; }
        out.position = after.qty;
        out.exch_ns = before.venue_ns;  // the earliest of the three reads: conservative about what is included
        return true;
      }
    }
    throw NetError("open order list does not end");
  }
  Positions read_positions() {
    Positions p;
    std::string cursor;
    for (int page = 0; page < 20; ++page) {
      Nanos t;
      const auto res = rest_.signed_get("/v5/position/list", "category=linear&settleCoin=" + cfg_.settle_coin + "&limit=200" + (cursor.empty() ? "" : "&cursor=" + cursor), t);
      if (page == 0) p.venue_ns = t;
      detail::dom::array list;
      if (res["list"].get_array().get(list)) throw NetError("positions without list");
      for (const auto e : list) {
        InstrId i;
        Lots q;
        const Entry k = codec_.position(e, i, q);
        if (k == Entry::Bad) throw NetError("position not understood (hedge mode is not supported)");
        if (k != Entry::Report) continue;
        p.qty[i] = q;
        detail::jint(e, "seq", p.seq[i]);
      }
      cursor = std::string(detail::jstr(res, "nextPageCursor"));
      if (cursor.empty() || list.size() == 0) return p;
    }
    throw NetError("position list does not end");
  }

  const OrderEntryEndpoints ep_;
  const Credentials cred_;
  const OrderGatewayConfig cfg_;
  const BybitPrivateCodec codec_;
  std::atomic<Nanos> offset_ns_{0};
  std::atomic<bool> connected_{false};
  Counters s_;

  std::mutex trade_mu_;
  std::unique_ptr<WsClient> trade_;    // writes: engine thread; reads and replacement: I/O thread; both under trade_mu_
  std::unique_ptr<WsClient> private_;  // I/O thread only
  std::uint64_t cancel_seq_ = 0;       // engine thread only
  std::int64_t history_floor_ms_ = 0, last_exec_ms_ = 0;  // venue time; I/O thread only once started
  simdjson::dom::parser parser_;       // I/O thread only

  SpscRing<Event> events_;             // I/O thread -> engine thread
  SpscRing<AccountSnapshot> accounts_; // REST thread -> engine thread
  std::mutex jobs_mu_;
  std::condition_variable_any jobs_cv_;
  std::deque<Job> jobs_;
  BybitRest rest_;     // REST thread
  BybitRest io_rest_;  // I/O thread (back-fill)
  mutable std::mutex error_mu_;
  std::string last_error_;
  std::jthread rest_thread_, io_;  // last: joined before anything they use is destroyed
};

}  // namespace hft::net
