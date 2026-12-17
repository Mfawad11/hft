#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <map>
#include <random>
#include <set>

#include "hft/net/bybit_order_gateway.hpp"
#include "mock_venue_process.hpp"

using namespace hft;
using namespace hft::net;

namespace {

const std::vector<InstrumentSpec> kSpecs = {InstrumentSpec::make("ADAUSDT", 0.0001, 1), InstrumentSpec::make("DOGEUSDT", 0.00001, 1)};

std::string text(std::int64_t units, double step) {
  char b[40];
  return {b, format_units(b, sizeof b, units, DecimalScale::from_step(step))};
}

OrderRequest order(OrderId id, Lots qty, Side side = Side::Buy, Tif tif = Tif::PostOnly, Ticks px = 1200) {
  OrderRequest o;
  o.id = id;
  o.side = side;
  o.tif = tif;
  o.px = px;
  o.qty = qty;
  return o;
}

Credentials test_credentials(const std::string& secret = "testSecretABCDEFGHIJKLMNOP") {
  const TempDir dir;
  return Credentials::from_file(dir.file("k", "api_key = testKey0123456789\napi_secret = " + secret + "\n"));
}

// Records callbacks the way an order manager sees them.
struct Listener : IExecListener {
  void on_exec(const ExecReport& r) override { execs.push_back(r); log += static_cast<char>("ARFCX"[static_cast<int>(r.type)]); }
  void on_account(const AccountSnapshot& s) override { accounts.push_back(s); }
  void on_gateway_state(bool up, Nanos) override { log += up ? '+' : '-'; }

  std::vector<ExecReport> of(OrderId id) const {
    std::vector<ExecReport> v;
    std::set<std::uint64_t> seen;
    for (const auto& e : execs) if (e.id == id && (e.exec_id == 0 || seen.insert(e.exec_id).second)) v.push_back(e);
    return v;
  }
  std::string kinds(OrderId id) const {  // A ack, R reject, F fill, C cancelled, X cancel reject; repeats of a fill removed
    std::string s;
    for (const auto& e : of(id)) s += "ARFCX"[static_cast<int>(e.type)];
    return s;
  }
  std::vector<ExecReport> execs;
  std::vector<AccountSnapshot> accounts;
  std::string log;
};

struct Session {
  explicit Session(const MockVenue& m, OrderGatewayConfig cfg = quick(), Credentials c = test_credentials())
      : gw(OrderEntryEndpoints::loopback(m.ws("/v5/trade"), m.ws("/v5/private"), m.http()), std::move(c), kSpecs, cfg) {}
  static OrderGatewayConfig quick() {
    OrderGatewayConfig c;
    c.backoff_min_ms = 20;
    c.backoff_max_ms = 100;
    return c;
  }
  bool until(const std::function<bool()>& f, int ms = 5000) { return eventually([&] { gw.poll(l); return f(); }, ms); }
  bool up() { return until([&] { return gw.connected() && l.log.find('+') != std::string::npos; }); }
  bool kinds(OrderId id, const std::string& want) { return until([&] { return l.kinds(id) == want; }); }
  const AccountSnapshot* account() {
    const std::size_t n = l.accounts.size();
    if (!gw.request_account(wall_now()) || !until([&] { return l.accounts.size() > n; })) return nullptr;
    return &l.accounts.back();
  }
  Listener l;
  BybitOrderGateway gw;
};

detail::dom::element json(detail::dom::parser& p, const std::string& s) {
  detail::dom::element e;
  REQUIRE(p.parse(s).get(e) == simdjson::SUCCESS);
  return e;
}

}  // namespace

TEST_CASE("prices and quantities are formatted exactly") {
  CHECK(text(1237, 0.0001) == "0.1237");
  CHECK(text(446873, 0.1) == "44687.3");
  CHECK(text(3, 0.5) == "1.5");
  CHECK(text(7, 5) == "35");
  CHECK(text(1, 0.00001) == "0.00001");
  CHECK(text(10, 0.1) == "1.0");
  CHECK(text(0, 0.01) == "0.00");
  CHECK(text(5, 1) == "5");
  CHECK(text(-1, 1).empty());
  CHECK(text(std::numeric_limits<std::int64_t>::max(), 0.5).empty());
  char b[4];
  CHECK(format_units(b, sizeof b, 12345, DecimalScale::from_step(0.1)) == 0);

  std::mt19937_64 rng(11);
  for (const double step : {1.0, 0.1, 0.5, 0.25, 0.01, 0.001, 0.0001, 0.00001, 0.0000005, 10.0}) {
    const DecimalScale sc = DecimalScale::from_step(step);
    for (int i = 0; i < 2000; ++i) {
      const auto v = static_cast<std::int64_t>(rng() >> (24 + rng() % 40));
      std::int64_t back = -1;
      const std::string s = text(v, step);
      REQUIRE(parse_units(s, sc, back));
      REQUIRE(back == v);
      REQUIRE(std::stod(s) == doctest::Approx(static_cast<double>(v) * step).epsilon(1e-12));
    }
  }
  std::int64_t v;
  const DecimalScale half = DecimalScale::from_step(0.5);
  CHECK((parse_units("1.50", half, v) && v == 3));
  for (const char* bad : {"", ".", "-1", "1.25", "1.2.3", "1e5", " 1", "1 ", "9999999999999999999"}) CHECK(!parse_units(bad, half, v));
}

TEST_CASE("outgoing messages match the documented format and never overrun the buffer") {
  OrderRequest o = order(1'881'000'000'000'123ull, 250, Side::Sell);
  const std::string want = "{\"reqId\":\"n1881000000000123-0S\",\"header\":{\"X-BAPI-TIMESTAMP\":\"1711001595207\",\"X-BAPI-RECV-WINDOW\":\"1000\"},\"op\":\"order.create\","
      "\"args\":[{\"category\":\"linear\",\"symbol\":\"ADAUSDT\",\"side\":\"Sell\",\"orderType\":\"Limit\",\"qty\":\"250\",\"price\":\"0.1200\",\"timeInForce\":\"PostOnly\","
      "\"orderLinkId\":\"1881000000000123\",\"reduceOnly\":false,\"positionIdx\":0,\"smpType\":\"CancelTaker\"}]}";
  std::vector<char> buf(640);
  CHECK(build_create(buf.data(), buf.size(), o, kSpecs[0], 1711001595207, 1000) == want);
  for (std::size_t cap = 0; cap < want.size(); ++cap) {
    const std::unique_ptr<char[]> tight(new char[cap + 1]);  // exact allocation, so a sanitizer sees any overrun
    REQUIRE(build_create(tight.get(), cap, o, kSpecs[0], 1711001595207, 1000).empty());
  }
  CHECK(build_cancel(buf.data(), buf.size(), 42, 1, kSpecs[1], 7, 1711001595207, 5000) ==
        "{\"reqId\":\"c42-1-7\",\"header\":{\"X-BAPI-TIMESTAMP\":\"1711001595207\",\"X-BAPI-RECV-WINDOW\":\"5000\"},\"op\":\"order.cancel\","
        "\"args\":[{\"category\":\"linear\",\"symbol\":\"DOGEUSDT\",\"orderLinkId\":\"42\"}]}");
  o.reduce_only = true;
  o.tif = Tif::Ioc;
  const std::string_view s = build_create(buf.data(), buf.size(), o, kSpecs[0], 1, 1);
  CHECK(s.find("\"timeInForce\":\"IOC\"") != std::string_view::npos);
  CHECK(s.find("\"reduceOnly\":true") != std::string_view::npos);
  // Largest values still fit the gateway's 640-byte buffer, and the request id its 36 characters.
  OrderRequest big = order(std::numeric_limits<OrderId>::max(), 999'999'999'999, Side::Sell, Tif::PostOnly, std::numeric_limits<Ticks>::max());
  CHECK(!build_create(buf.data(), buf.size(), big, kSpecs[1], 4'102'444'800'000, 60'000).empty());
  for (auto bad : {order(0, 1), order(1, 0), order(1, -5), order(1, 1, Side::Buy, Tif::Gtc, 0)}) CHECK(build_create(buf.data(), buf.size(), bad, kSpecs[0], 1, 1).empty());
  // Signature computed independently with Python's hmac module.
  CHECK(build_auth(test_credentials(), 1662350400000) == "{\"op\":\"auth\",\"args\":[\"testKey0123456789\",1662350400000,\"76d4a87d5cf9fd818594cb63c147c91ac60979eba38978be2dc8fdad67f020ac\"]}");
}

TEST_CASE("request ids carry what a reject report needs") {
  RequestId r;
  CHECK((parse_request_id("n123-1S", r) && !r.is_cancel && r.id == 123 && r.instr == 1 && r.side == Side::Sell));
  CHECK((parse_request_id("n18446744073709551615-0B", r) && r.id == std::numeric_limits<OrderId>::max() && r.side == Side::Buy));
  CHECK((parse_request_id("c9-0-12", r) && r.is_cancel && r.id == 9 && r.instr == 0));
  for (const char* bad : {"", "n1", "x1-0B", "n1-9B", "n1-0Q", "n1-0B3", "n-0B", "c1-0", "n99999999999999999999-0B"}) CHECK(!parse_request_id(bad, r));
}

TEST_CASE("only certain refusals count as refusals") {
  CHECK(classify_create(0) == Verdict::Accepted);
  for (const int c : {10001, 10002, 10004, 10006, 10019, 10429, 110003, 110007, 110017}) CHECK(classify_create(c) == Verdict::Refused);
  for (const int c : {10000, 10014, 10016, 20006, 110030, 110072, 110079, 170001, 999999, -1}) CHECK(classify_create(c) == Verdict::Unknown);
  CHECK(reason_from_code(10006) == VenueReason::RateLimited);
  CHECK(reason_from_code(110007) == VenueReason::InsufficientMargin);
  CHECK(reason_from_code(110001) == VenueReason::UnknownOrder);
}

TEST_CASE("execution entries, including the example from the venue's documentation") {
  const std::vector<InstrumentSpec> btc = {InstrumentSpec::make("BTCUSDT", 0.1, 0.001)};
  const BybitPrivateCodec codec(btc);
  detail::dom::parser p;
  const std::string doc = R"({"category":"linear","symbol":"BTCUSDT","closedSize":"0.5","execFee":"26.3725275","execId":"0ab1bdf7-4219-438b-b30a-32ec863018f7","execPrice":"95900.1","execQty":"0.5","execType":"Trade","execValue":"47950.05","feeRate":"0.00055","leavesQty":"0","orderId":"9aac161b","orderLinkId":"","orderPrice":"94942.5","orderQty":"0.5","orderType":"Market","side":"Sell","execTime":"1746270400353","isMaker":false,"seq":140612148849382,"extraFees":[{"feeCoin":"USDT","feeType":"GST","subFeeType":"IND_GST","feeRate":"0.0000675","fee":"0.006403779"}],"feeCurrency":"USDT"})";
  ExecReport r;
  REQUIRE(codec.execution(json(p, doc), 77, r) == Entry::Report);
  CHECK((r.id == 0 && r.type == ExecType::Fill && r.side == Side::Sell && !r.maker));  // id 0: not placed by us
  CHECK((r.last_px == 959001 && r.last_qty == 500 && r.cum_qty == 500 && r.leaves_qty == 0));
  CHECK(r.fee == doctest::Approx(26.3725275 + 0.006403779));
  CHECK((r.exch_ns == 1746270400353 * kMilli && r.recv_ns == 77 && r.exec_id != 0));

  auto with = [&](const std::string& from, const std::string& to) {
    std::string s = doc;
    const auto at = s.find(from);
    REQUIRE(at != std::string::npos);
    return codec.execution(json(p, s.replace(at, from.size(), to)), 1, r);
  };
  CHECK(with("\"orderLinkId\":\"\"", "\"orderLinkId\":\"123\"") == Entry::Report);
  CHECK(r.id == 123);
  CHECK((with("\"leavesQty\":\"0\"", "\"leavesQty\":\"0.2\"") == Entry::Report && r.cum_qty == 300 && r.leaves_qty == 200));
  CHECK((with("\"execFee\":\"26.3725275\"", "\"execFee\":\"-1.5\"") == Entry::Report && r.fee < 0));  // maker rebate
  CHECK(with("BTCUSDT", "ETHUSDT") == Entry::Foreign);
  CHECK(with("\"Trade\"", "\"Funding\"") == Entry::Skip);
  CHECK(with("\"Trade\"", "\"AdlTrade\"") == Entry::Report);
  CHECK(with("95900.1", "95900.15") == Entry::Bad);  // off the tick grid: our metadata is wrong
  CHECK(with("\"execFee\":\"26.3725275\"", "\"execFee\":\"\"") == Entry::Bad);
  CHECK(with("\"Sell\"", "\"\"") == Entry::Bad);
  CHECK(with("\"execId\":\"0ab1bdf7-4219-438b-b30a-32ec863018f7\"", "\"execId\":\"\"") == Entry::Bad);
  CHECK(hash_exec_id("a") != hash_exec_id("b"));
}

TEST_CASE("order entries: every status") {
  const BybitPrivateCodec codec(kSpecs);
  detail::dom::parser p;
  auto run = [&](const std::string& status, const std::string& reason, const std::string& cum, ExecReport& r, const std::string& link = "55") {
    return codec.order(json(p, R"({"symbol":"DOGEUSDT","orderLinkId":")" + link + R"(","side":"Buy","qty":"100","orderStatus":")" + status + R"(","rejectReason":")" + reason +
                                R"(","cumExecQty":")" + cum + R"(","updatedTime":"1700000000000"})"), 5, r);
  };
  struct Row { const char *status, *reason, *cum; Entry entry; ExecType type; VenueReason why; };
  for (const Row& w : std::vector<Row>{
           {"New", "EC_NoError", "0", Entry::Report, ExecType::Ack, VenueReason::None},
           {"PartiallyFilled", "EC_NoError", "40", Entry::Skip, {}, {}},
           {"Filled", "EC_NoError", "100", Entry::Skip, {}, {}},
           {"Filled", "EC_OrigClOrdIDDoesNotExist", "100", Entry::Report, ExecType::CancelReject, VenueReason::UnknownOrder},
           {"Cancelled", "EC_PerCancelRequest", "40", Entry::Report, ExecType::Cancelled, VenueReason::None},
           {"Cancelled", "EC_NoImmediateQtyToFill", "40", Entry::Report, ExecType::Cancelled, VenueReason::None},
           {"Cancelled", "EC_BySelfMatch", "0", Entry::Report, ExecType::Cancelled, VenueReason::Other},
           {"Cancelled", "EC_PostOnlyWillTakeLiquidity", "0", Entry::Report, ExecType::Reject, VenueReason::PostOnlyWouldCross},
           {"Rejected", "EC_PostOnlyWillTakeLiquidity", "0", Entry::Report, ExecType::Reject, VenueReason::PostOnlyWouldCross},
           {"Rejected", "EC_NoError", "0", Entry::Report, ExecType::Reject, VenueReason::Other},
           {"Triggered", "EC_NoError", "0", Entry::Bad, {}, {}}}) {
    ExecReport r;
    INFO(w.status, " ", w.reason);
    CHECK(run(w.status, w.reason, w.cum, r) == w.entry);
    if (w.entry == Entry::Report) CHECK((r.type == w.type && r.reason == w.why && r.id == 55 && r.instr == 1 && r.cum_qty == std::stoi(w.cum)));
  }
  ExecReport r;
  CHECK(run("New", "EC_NoError", "0", r, "") == Entry::Foreign);
  CHECK(run("New", "EC_NoError", "0", r, "web-123") == Entry::Foreign);
  CHECK((run("New", "EC_NoError", "0", r) == Entry::Report && r.leaves_qty == 100));
}

TEST_CASE("positions: sign, flat, hedge mode refused") {
  const BybitPrivateCodec codec(kSpecs);
  detail::dom::parser p;
  InstrId i;
  Lots q;
  CHECK((codec.position(json(p, R"({"positionIdx":0,"symbol":"ADAUSDT","side":"Sell","size":"30"})"), i, q) == Entry::Report && i == 0 && q == -30));
  CHECK((codec.position(json(p, R"({"positionIdx":0,"symbol":"ADAUSDT","side":"","size":"0"})"), i, q) == Entry::Report && q == 0));
  CHECK(codec.position(json(p, R"({"positionIdx":1,"symbol":"ADAUSDT","side":"Buy","size":"30"})"), i, q) == Entry::Bad);
  CHECK(codec.position(json(p, R"({"positionIdx":0,"symbol":"ADAUSDT","side":"","size":"30"})"), i, q) == Entry::Bad);
}

TEST_CASE("endpoints: testnet and loopback are uncapped, mainnet is bounded by its authorization") {
  CHECK(OrderEntryEndpoints::testnet().permits(1e9, false, wall_now()));
  if constexpr (kLiveCompiled) {
    const TempDir dir;
    GateInputs in;
    in.mode = "live";
    in.config_hash = 1;
    in.requested_capital_usdt = 100;
    in.now = 1'797'400'000 * kSecond;
    in.authorization_file = dir.file("a", "hft-live-authorization 1\nconfig_hash = 0000000000000001\ncapital_cap_usdt = 100\nexpires_utc = 2026-12-17T00:00:00Z\n");
    const std::string phrase = LiveGate::confirmation_phrase(1);
    in.confirmation = phrase.c_str();
    const GateDecision d = LiveGate::evaluate(in);
    REQUIRE(d.endpoints);
    const auto& e = *d.endpoints;
    CHECK(e.permits(100, false, in.now));
    CHECK(!e.permits(100.01, false, in.now));
    CHECK(!e.permits(1, false, e.expires_ns()));
    CHECK(e.permits(1, true, e.expires_ns() + kDay));  // closing a position stays possible
  }
}

TEST_CASE("order lifecycle against the mock venue") {
  std::string expected_violations = "[]";
  const MockVenue mock;
  REQUIRE_MOCK(mock);
  Session s(mock);
  CHECK(!s.gw.send(order(1, 10), wall_now()));  // not connected: guaranteed not sent
  CHECK(!s.gw.cancel_all(wall_now()));          // not started
  s.gw.start();
  REQUIRE_MESSAGE(s.up(), s.gw.last_error());
  CHECK(s.l.log == "+");
  auto send = [&](const OrderRequest& o) { return s.gw.send(o, wall_now()); };
  auto cancel = [&](OrderId id) { return s.gw.cancel(id, 0, wall_now()); };

  SUBCASE("rest, cancel, cancel again") {
    REQUIRE(send(order(100, 10)));
    CHECK(s.kinds(100, "A"));
    REQUIRE(cancel(100));
    CHECK(s.kinds(100, "AC"));
    REQUIRE(cancel(100));
    CHECK(s.kinds(100, "ACX"));
    CHECK(s.l.execs.back().reason == VenueReason::UnknownOrder);
    CHECK(s.gw.stats().rate_limit_remaining == 9);
  }
  SUBCASE("refusals") {
    REQUIRE(send(order(101, 11, Side::Sell)));
    CHECK(s.kinds(101, "R"));
    CHECK((s.l.execs.back().reason == VenueReason::InsufficientMargin && s.l.execs.back().side == Side::Sell));
    REQUIRE(send(order(102, 12)));
    CHECK(s.kinds(102, "R"));
    CHECK(s.l.execs.back().reason == VenueReason::PostOnlyWouldCross);
    CHECK(!send(order(103, 0)));
    OrderRequest other = order(104, 10);
    other.instr = 5;
    CHECK(!send(other));
    CHECK(s.gw.stats().refused_locally == 2);
  }
  SUBCASE("partial fills, duplicates, IOC remainder, cancel losing the race") {
    REQUIRE(send(order(110, 20)));
    CHECK(s.kinds(110, "AFF"));
    const auto f = s.l.of(110);
    CHECK((f[1].last_qty == 8 && f[1].cum_qty == 8 && f[1].leaves_qty == 12 && f[1].last_px == 1200 && f[1].maker));
    CHECK((f[2].last_qty == 12 && f[2].cum_qty == 20 && f[2].leaves_qty == 0 && f[1].exec_id != f[2].exec_id));
    CHECK(f[1].fee == doctest::Approx(8 * 0.12 * 2e-4));
    CHECK((f[1].recv_ns > 0 && std::abs(f[1].recv_ns - f[1].exch_ns) < kSecond));
    REQUIRE(send(order(111, 21)));
    CHECK(s.until([&] { return std::count_if(s.l.execs.begin(), s.l.execs.end(), [](const ExecReport& r) { return r.id == 111 && r.type == ExecType::Fill; }) == 2; }));
    CHECK(s.l.kinds(111) == "AF");  // both copies carry the same exec_id
    REQUIRE(send(order(112, 70, Side::Sell, Tif::Ioc)));
    CHECK(s.kinds(112, "FC"));
    CHECK((!s.l.of(112)[0].maker && s.l.of(112)[1].cum_qty == 3 && s.l.of(112)[1].reason == VenueReason::None));
    REQUIRE(send(order(113, 80)));
    CHECK(s.kinds(113, "A"));
    REQUIRE(cancel(113));
    CHECK(s.kinds(113, "AFX"));
  }
  SUBCASE("executions we did not order are reported with id 0") {
    REQUIRE(send(order(120, 60)));
    CHECK(s.kinds(0, "F"));
    CHECK((s.l.of(0)[0].side == Side::Sell && s.l.of(0)[0].last_qty == 7));
    CHECK(s.gw.stats().foreign_executions == 1);
    const AccountSnapshot* a = s.account();
    REQUIRE(a);
    CHECK((a->complete && a->position[0] == -7 && a->n_open == 1));
  }
  SUBCASE("lost replies stay open questions until reconciliation answers them") {
    for (const auto& [id, qty] : {std::pair<OrderId, Lots>{130, 40}, {131, 41}, {132, 50}, {133, 10}}) REQUIRE(send(order(id, qty)));
    CHECK(s.kinds(133, "A"));
    CHECK(s.until([&] { return s.gw.stats().ambiguous_replies == 1; }));
    for (const OrderId id : {130, 131, 132}) CHECK(s.l.kinds(id).empty());  // neither acknowledged nor declared dead
    const AccountSnapshot* a = s.account();
    REQUIRE(a);
    REQUIRE_MESSAGE(a->complete, s.gw.last_error());  // needed a retry: the mock moves a sequence number in between
    std::set<OrderId> open;
    for (std::size_t i = 0; i < a->n_open; ++i) open.insert(a->open[i].id);
    CHECK(open == std::set<OrderId>{130, 132, 133});  // three orders over two pages; 131 never arrived
    CHECK((a->recv_ns >= a->exch_ns - kSecond && a->exch_ns > 0));
    expected_violations = "[\"reqId n133-0B\"]";
    REQUIRE(send(order(133, 10)));  // same id twice: the venue refuses the copy, the original is untouched
    CHECK(s.until([&] { return s.gw.stats().ambiguous_replies == 2; }));
    CHECK(s.l.kinds(133) == "A");
  }
  SUBCASE("link drops with an order live: missed fills arrive before the gateway reports itself up") {
    REQUIRE(send(order(140, 20)));
    CHECK(s.kinds(140, "AFF"));
    REQUIRE(send(order(141, 30)));
    CHECK(s.until([&] { return s.l.log.find('-') != std::string::npos; }));
    CHECK(s.until([&] { return s.gw.connected() && s.l.log.back() == '+'; }));
    CHECK(s.l.kinds(141) == "AF");
    CHECK((s.l.of(141)[1].last_qty == 4 && s.l.of(141)[1].leaves_qty == 26));
    CHECK(s.l.log.find('F', s.l.log.find('-')) < s.l.log.rfind('+'));
    CHECK(s.gw.stats().backfilled == 3);
    const AccountSnapshot* a = s.account();
    REQUIRE(a);
    REQUIRE(a->complete);
    CHECK((a->position[0] == 24 && a->n_open == 1 && a->open[0].id == 141 && a->open[0].cum_qty == 4 && a->open[0].qty == 30));
    REQUIRE(cancel(141));  // the new session works
    CHECK(s.kinds(141, "AFC"));
  }
  SUBCASE("an unreadable execution drops the session and is recovered from history") {
    REQUIRE(send(order(150, 90)));
    CHECK(s.until([&] { return s.l.log.find('-') != std::string::npos && s.l.log.back() == '+'; }));
    CHECK(s.l.kinds(150) == "AF");
    CHECK(s.l.of(150)[1].last_qty == 5);
    CHECK(s.gw.last_error().find("not understood") != std::string::npos);
  }
  SUBCASE("cancel-all reaches every order on both instruments") {
    OrderRequest doge = order(161, 10, Side::Sell, Tif::PostOnly, 12001);
    doge.instr = 1;
    REQUIRE(send(order(160, 10)));
    REQUIRE(send(doge));
    CHECK((s.kinds(160, "A") && s.kinds(161, "A")));
    REQUIRE(s.gw.cancel_all(wall_now()));
    CHECK((s.kinds(160, "AC") && s.kinds(161, "AC")));
    const AccountSnapshot* a = s.account();
    REQUIRE(a);
    CHECK((a->complete && a->n_open == 0));
  }
  SUBCASE("an order that would reach the venue too late is refused there") {
    s.gw.set_clock_offset(-3 * kSecond);  // equivalent to three seconds in a stalled queue
    REQUIRE(send(order(170, 10)));
    CHECK(s.kinds(170, "R"));
    s.gw.set_clock_offset(0);
    REQUIRE(send(order(171, 10)));
    CHECK(s.kinds(171, "A"));
  }
  detail::dom::parser p;
  detail::dom::element e;
  REQUIRE(p.parse(HttpClient(mock.http()).get("/_violations").body).get(e) == simdjson::SUCCESS);
  CHECK(simdjson::minify(e["result"]["list"]) == expected_violations);  // nothing malformed or repeated, unless on purpose
}

TEST_CASE("history before the start of this process is delivered only on request") {
  const MockVenue mock;
  REQUIRE_MOCK(mock);
  const Nanos before = wall_now();
  {
    Session first(mock);
    first.gw.start();
    REQUIRE(first.up());
    REQUIRE(first.gw.send(order(200, 20), wall_now()));
    REQUIRE(first.kinds(200, "AFF"));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  Session plain(mock);
  plain.gw.start();
  REQUIRE(plain.up());
  REQUIRE(plain.gw.send(order(201, 30), wall_now()));  // drops the link, which forces a back-fill with overlap
  CHECK(plain.until([&] { return plain.l.log.find('-') != std::string::npos && plain.l.log.back() == '+'; }));
  INFO(plain.l.log, " ", plain.gw.last_error());
  CHECK(plain.l.kinds(201) == "AF");
  CHECK(plain.l.kinds(200).empty());  // the earlier run's fills are not replayed as news
  Session resumed(mock);
  resumed.gw.start(before);
  REQUIRE(resumed.up());
  CHECK(resumed.l.kinds(200) == "FF");
}

TEST_CASE("wrong credentials never connect and never leak") {
  const MockVenue mock;
  REQUIRE_MOCK(mock);
  Session s(mock, Session::quick(), test_credentials("wrongSecret99"));
  s.gw.start();
  CHECK(s.until([&] { return s.gw.last_error().find("refused by the venue") != std::string::npos; }));
  CHECK(!s.gw.connected());
  CHECK(!s.gw.send(order(1, 10), wall_now()));
  const std::string e = s.gw.last_error();
  CHECK(e.find("testKey") == std::string::npos);
  CHECK(e.find("<redacted>") != std::string::npos);  // the mock echoes the key, as the venue does
  const AccountSnapshot* a = s.account();
  REQUIRE(a);
  CHECK(!a->complete);  // a failed query is announced as such
  CHECK(s.gw.last_error().find("testKey") == std::string::npos);
}
