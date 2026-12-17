// Bybit v5 REST calls: clock sync, instrument metadata, and the signed endpoints used for
// reconciliation. None of this is on the latency path.
#pragma once
#include <simdjson.h>

#include <atomic>
#include <cmath>
#include <string>
#include <thread>

#include "hft/net/clock_offset.hpp"
#include "hft/net/credentials.hpp"
#include "hft/net/http_client.hpp"

namespace hft::net {

class VenueError : public NetError {
 public:
  VenueError(int c, const std::string& what) : NetError(what), code(c) {}
  int code;
};

namespace detail {
namespace dom = simdjson::dom;

// Missing or differently typed fields come back empty / false; callers decide whether that is fatal.
inline std::string_view jstr(const dom::element& e, const char* key) {
  std::string_view s;
  return e[key].get_string().get(s) == simdjson::SUCCESS ? s : std::string_view{};
}
// Integer given either as a number or as a decimal string (the venue uses both).
inline bool jint(const dom::element& e, const char* key, std::int64_t& out) {
  if (e[key].get_int64().get(out) == simdjson::SUCCESS) return true;
  const std::string_view s = jstr(e, key);
  if (s.empty()) return false;
  const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  return ec == std::errc{} && p == s.data() + s.size();
}
inline bool jbool(const dom::element& e, const char* key) {
  bool b = false;
  return e[key].get_bool().get(b) == simdjson::SUCCESS && b;
}
inline bool jdouble(std::string_view s, double& out) {
  const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  return ec == std::errc{} && p == s.data() + s.size() && std::isfinite(out);
}
}  // namespace detail

class BybitRest {
 public:
  // `cred` may be null for public endpoints and must outlive this object otherwise.
  explicit BybitRest(const std::string& base, const Credentials* cred = nullptr, int timeout_ms = 5000, int recv_window_ms = 5000)
      : http_(base, timeout_ms), cred_(cred), window_(std::to_string(recv_window_ms)) {}

  void set_clock_offset(Nanos offset_ns) { offset_ns_ = offset_ns; }

  // --- public ---------------------------------------------------------------------------------
  // Keeps the connection open between samples so that a sample is one round trip, not a handshake.
  ClockOffset measure_clock_offset(int samples = 8, int spacing_ms = 20) {
    ClockOffset est;
    http_.warm_up();
    for (int i = 0; i < samples; ++i) {
      if (i) std::this_thread::sleep_for(std::chrono::milliseconds(spacing_ms));
      const Nanos wall = wall_now(), mono = mono_now();
      const HttpResponse r = http_.get("/v5/market/time");
      const Nanos rtt = mono_now() - mono;
      std::int64_t venue_ns = 0;
      if (!detail::jint(result(r), "timeNano", venue_ns)) throw NetError("no timeNano in the server time response");
      est.add(wall, rtt, venue_ns);
    }
    return est;
  }

  InstrumentSpec instrument(const std::string& symbol) {
    const HttpResponse r = http_.get("/v5/market/instruments-info?category=linear&symbol=" + checked_symbol(symbol));
    detail::dom::array list;
    if (result(r)["list"].get_array().get(list) || list.size() != 1) throw NetError("instrument not found: " + symbol);
    const detail::dom::element i = *list.begin();
    if (detail::jstr(i, "status") != "Trading") throw NetError("instrument is not trading: " + symbol);
    detail::dom::element price, lot;
    double tick, step, min_notional = 5.0;
    if (i["priceFilter"].get(price) || i["lotSizeFilter"].get(lot) || !detail::jdouble(detail::jstr(price, "tickSize"), tick) ||
        !detail::jdouble(detail::jstr(lot, "qtyStep"), step))
      throw NetError("instrument metadata incomplete: " + symbol);
    detail::jdouble(detail::jstr(lot, "minNotionalValue"), min_notional);
    return InstrumentSpec::make(symbol, tick, step, min_notional);
  }

  // --- signed ---------------------------------------------------------------------------------
  // Both return the "result" element and the venue's response time. The element stays valid until the
  // next call on this object. Throws VenueError when retCode != 0.
  detail::dom::element signed_get(const std::string& path, const std::string& query, Nanos& venue_ns) {
    return result(http_.get(path + "?" + query, sign(query)), &venue_ns);
  }
  detail::dom::element signed_post(const std::string& path, const std::string& json, Nanos& venue_ns) {
    return result(http_.post(path, json, sign(json)), &venue_ns);
  }

  static std::string prehash(std::string_view timestamp, std::string_view key, std::string_view window, std::string_view payload) {
    std::string s;
    s.reserve(timestamp.size() + key.size() + window.size() + payload.size());
    return s.append(timestamp).append(key).append(window).append(payload);
  }

 private:
  static const std::string& checked_symbol(const std::string& s) {
    for (const char c : s)
      if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) throw NetError("bad symbol: " + s);
    return s;
  }
  HttpClient::Headers sign(const std::string& payload) const {
    if (!cred_) throw NetError("signed request without credentials");
    const std::string ts = std::to_string((wall_now() + offset_ns_) / kMilli);
    const auto sig = hmac_sha256_hex(cred_->secret.view(), prehash(ts, cred_->key.view(), window_, payload));
    return {{"X-BAPI-API-KEY", std::string(cred_->key.view())},
            {"X-BAPI-TIMESTAMP", ts},
            {"X-BAPI-RECV-WINDOW", window_},
            {"X-BAPI-SIGN", std::string(sig.data(), sig.size())}};
  }
  detail::dom::element result(const HttpResponse& r, Nanos* venue_ns = nullptr) {
    if (r.status != 200) throw VenueError(r.status, "HTTP status " + std::to_string(r.status));
    detail::dom::element doc, res;
    std::int64_t code = -1, ms = 0;
    if (parser_.parse(r.body).get(doc) || !detail::jint(doc, "retCode", code)) throw NetError("unparseable REST response");
    if (code != 0) {
      const std::string_view msg = detail::jstr(doc, "retMsg");
      throw VenueError(static_cast<int>(code), "venue error " + std::to_string(code) + ": " + (cred_ ? cred_->redact(msg) : std::string(msg)));
    }
    if (doc["result"].get(res)) throw NetError("REST response without result");
    if (venue_ns) {
      if (!detail::jint(doc, "time", ms)) throw NetError("REST response without time");
      *venue_ns = ms * kMilli;
    }
    return res;
  }

  HttpClient http_;
  const Credentials* cred_;
  std::string window_;
  std::atomic<Nanos> offset_ns_{0};
  simdjson::dom::parser parser_;
};

}  // namespace hft::net
