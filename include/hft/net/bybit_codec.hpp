// Message formats of Bybit v5 order entry and the private stream, free of any I/O so that every
// mapping can be unit tested. Sources and open questions: docs/venue_bybit.md.
#pragma once
#include <charconv>
#include <cstring>
#include <span>
#include <string_view>

#include "hft/core/orders.hpp"
#include "hft/net/bybit_rest.hpp"

namespace hft::net {

// --- exact decimals -------------------------------------------------------------------------------

// Integer ticks or lots to a decimal string without going through floating point.
// Returns the length, or 0 if the value is negative, overflows or does not fit.
inline std::size_t format_units(char* out, std::size_t cap, std::int64_t units, const DecimalScale& s) {
  std::int64_t v;
  if (units < 0 || __builtin_mul_overflow(units, s.unit, &v)) return 0;
  char tmp[24];
  const auto [end, ec] = std::to_chars(tmp, tmp + sizeof tmp, v);
  if (ec != std::errc{}) return 0;
  const auto digits = static_cast<std::size_t>(end - tmp);
  const auto frac = static_cast<std::size_t>(s.decimals);
  const std::size_t whole = digits > frac ? digits - frac : 0;
  const std::size_t len = (whole ? whole : 1) + (frac ? 1 + frac : 0);
  if (len > cap) return 0;
  char* p = out;
  if (whole) { std::memcpy(p, tmp, whole); p += whole; } else *p++ = '0';
  if (frac) {
    *p++ = '.';
    for (std::size_t i = digits; i < frac; ++i) *p++ = '0';
    std::memcpy(p, tmp + whole, digits - whole);
  }
  return len;
}

// Inverse of format_units. Rejects anything that is not an exact multiple of the unit.
inline bool parse_units(std::string_view s, const DecimalScale& sc, std::int64_t& out) {
  std::int64_t v = 0;
  int frac = -1, digits = 0;
  for (const char c : s) {
    if (c == '.') {
      if (frac >= 0) return false;
      frac = 0;
      continue;
    }
    if (c < '0' || c > '9' || ++digits > 18) return false;
    if (frac >= 0) {
      if (frac >= sc.decimals) {
        if (c != '0') return false;
        continue;
      }
      ++frac;
    }
    v = v * 10 + (c - '0');
  }
  if (digits == 0) return false;
  for (int i = frac < 0 ? 0 : frac; i < sc.decimals; ++i)
    if (__builtin_mul_overflow(v, std::int64_t{10}, &v)) return false;
  if (v % sc.unit != 0) return false;
  out = v / sc.unit;
  return true;
}

// --- outgoing -------------------------------------------------------------------------------------

// Appends to a caller-owned buffer; a write that does not fit clears ok() instead of overrunning.
class TextWriter {
 public:
  TextWriter(char* buf, std::size_t cap) : begin_(buf), p_(buf), end_(buf + cap) {}
  TextWriter& lit(std::string_view s) {
    if (static_cast<std::size_t>(end_ - p_) < s.size()) { ok_ = false; return *this; }
    std::memcpy(p_, s.data(), s.size());
    p_ += s.size();
    return *this;
  }
  TextWriter& num(std::uint64_t v) {
    const auto [e, ec] = std::to_chars(p_, end_, v);
    if (ec != std::errc{}) ok_ = false; else p_ = e;
    return *this;
  }
  TextWriter& units(std::int64_t v, const DecimalScale& s) {
    const std::size_t n = format_units(p_, static_cast<std::size_t>(end_ - p_), v, s);
    if (n == 0) ok_ = false;
    p_ += n;
    return *this;
  }
  bool ok() const { return ok_; }
  std::string_view view() const { return {begin_, static_cast<std::size_t>(p_ - begin_)}; }

 private:
  char *begin_, *p_, *end_;
  bool ok_ = true;
};

constexpr std::string_view venue_tif(Tif t) {
  constexpr std::string_view n[] = {"PostOnly", "GTC", "IOC", "FOK"};
  return n[static_cast<int>(t)];
}

// reqId identifies the request in the venue's reply. It carries what a reject report needs, so the
// gateway keeps no per-order state: "n<id>-<instr><B|S>" for new, "c<id>-<instr>-<k>" for cancel
// (k makes repeated cancels of one order unique, which the venue requires).
struct RequestId {
  bool is_cancel = false;
  OrderId id = 0;
  InstrId instr = 0;
  Side side = Side::Buy;
};

inline bool parse_request_id(std::string_view s, RequestId& out) {
  if (s.size() < 4 || (s[0] != 'n' && s[0] != 'c')) return false;
  out.is_cancel = s[0] == 'c';
  const char* const end = s.data() + s.size();
  auto [p, ec] = std::from_chars(s.data() + 1, end, out.id);
  if (ec != std::errc{} || end - p < 3 || *p != '-') return false;
  unsigned instr = 0;
  const auto r = std::from_chars(p + 1, end, instr);
  if (r.ec != std::errc{} || instr >= kMaxInstruments || r.ptr == end) return false;
  out.instr = static_cast<InstrId>(instr);
  if (out.is_cancel) return *r.ptr == '-';
  out.side = *r.ptr == 'S' ? Side::Sell : Side::Buy;
  return (*r.ptr == 'S' || *r.ptr == 'B') && r.ptr + 1 == end;
}

// Returns an empty view if the order cannot be represented (bad price or quantity, buffer too small).
// smpType CancelTaker makes the venue drop our order rather than trade against our own quote.
inline std::string_view build_create(char* buf, std::size_t cap, const OrderRequest& o, const InstrumentSpec& spec, std::int64_t venue_ms, int window_ms) {
  if (o.qty <= 0 || o.px <= 0 || o.id == 0) return {};
  TextWriter w(buf, cap);
  w.lit("{\"reqId\":\"n").num(o.id).lit("-").num(o.instr).lit(o.side == Side::Buy ? "B" : "S")
      .lit("\",\"header\":{\"X-BAPI-TIMESTAMP\":\"").num(static_cast<std::uint64_t>(venue_ms))
      .lit("\",\"X-BAPI-RECV-WINDOW\":\"").num(static_cast<std::uint64_t>(window_ms))
      .lit("\"},\"op\":\"order.create\",\"args\":[{\"category\":\"linear\",\"symbol\":\"").lit(spec.symbol)
      .lit("\",\"side\":\"").lit(to_string(o.side))
      .lit("\",\"orderType\":\"Limit\",\"qty\":\"").units(o.qty, spec.qty_scale)
      .lit("\",\"price\":\"").units(o.px, spec.px_scale)
      .lit("\",\"timeInForce\":\"").lit(venue_tif(o.tif))
      .lit("\",\"orderLinkId\":\"").num(o.id)
      .lit(o.reduce_only ? "\",\"reduceOnly\":true" : "\",\"reduceOnly\":false")
      .lit(",\"positionIdx\":0,\"smpType\":\"CancelTaker\"}]}");
  return w.ok() ? w.view() : std::string_view{};
}

inline std::string_view build_cancel(char* buf, std::size_t cap, OrderId id, InstrId instr, const InstrumentSpec& spec, std::uint64_t attempt, std::int64_t venue_ms, int window_ms) {
  TextWriter w(buf, cap);
  w.lit("{\"reqId\":\"c").num(id).lit("-").num(instr).lit("-").num(attempt)
      .lit("\",\"header\":{\"X-BAPI-TIMESTAMP\":\"").num(static_cast<std::uint64_t>(venue_ms))
      .lit("\",\"X-BAPI-RECV-WINDOW\":\"").num(static_cast<std::uint64_t>(window_ms))
      .lit("\"},\"op\":\"order.cancel\",\"args\":[{\"category\":\"linear\",\"symbol\":\"").lit(spec.symbol)
      .lit("\",\"orderLinkId\":\"").num(id).lit("\"}]}");
  return w.ok() ? w.view() : std::string_view{};
}

// {"op":"auth","args":[key, expires, HMAC("GET/realtime"+expires)]}
inline std::string build_auth(const Credentials& c, std::int64_t expires_ms) {
  const std::string exp = std::to_string(expires_ms);
  const auto sig = hmac_sha256_hex(c.secret.view(), "GET/realtime" + exp);
  return "{\"op\":\"auth\",\"args\":[\"" + std::string(c.key.view()) + "\"," + exp + ",\"" + std::string(sig.data(), sig.size()) + "\"]}";
}

// --- incoming -------------------------------------------------------------------------------------

enum class Verdict : std::uint8_t {
  Accepted,  // request accepted; the order stream reports what happens to the order
  Refused,   // definitely not executed
  Unknown,   // the order may or may not exist: wait for the stream or reconcile
};

// Only codes known to mean "not processed" are treated as refusals. Everything else, including codes
// added by the venue later, stays Unknown: believing a live order dead is the dangerous mistake.
inline Verdict classify_create(std::int64_t code) {
  if (code == 0) return Verdict::Accepted;
  if (code == 110030 || code == 110072 || code == 110079) return Verdict::Unknown;  // duplicate id, still processing
  if (code >= 110001 && code <= 110100) return Verdict::Refused;
  switch (code) {
    case 10001: case 10002: case 10003: case 10004: case 10005: case 10006: case 10007: case 10008: case 10009: case 10010:
    case 10017: case 10018: case 10019: case 10024: case 10027: case 10028: case 10029: case 10403: case 10404: case 10429:
    case 20003:
      return Verdict::Refused;
    default:  // 10000 timeout, 10014/20006 duplicate request, 10016 internal error, unlisted codes
      return Verdict::Unknown;
  }
}
inline VenueReason reason_from_code(std::int64_t code) {
  switch (code) {
    case 0: return VenueReason::None;
    case 10006: case 10018: case 10403: case 10429: case 20003: return VenueReason::RateLimited;
    case 110004: case 110006: case 110007: case 110012: case 110014: case 110044: case 110045: case 110051: case 110052: case 110053:
      return VenueReason::InsufficientMargin;
    case 110001: case 110008: case 110010: case 110019: return VenueReason::UnknownOrder;
    case 10001: case 10404: case 110003: case 110017: case 110032: case 110049: return VenueReason::InvalidParams;
    default: return VenueReason::Other;
  }
}
inline VenueReason reason_from_text(std::string_view r) {
  if (r.empty() || r == "EC_NoError" || r == "EC_PerCancelRequest") return VenueReason::None;
  if (r == "EC_PostOnlyWillTakeLiquidity") return VenueReason::PostOnlyWouldCross;
  if (r == "EC_NoImmediateQtyToFill" || r == "EC_NoEnoughQtyToFill" || r == "EC_CancelForNoFullFill") return VenueReason::None;  // normal IOC/FOK ending
  if (r == "EC_OrigClOrdIDDoesNotExist" || r == "EC_OrderNotExist" || r == "EC_TooLateToCancel") return VenueReason::UnknownOrder;
  if (r == "EC_LimitOrderInvalidPrice" || r == "EC_InvalidPriceScale" || r == "EC_QtyCannotBeZero" || r == "EC_EcInvalidQty") return VenueReason::InvalidParams;
  return VenueReason::Other;
}

// 64-bit id from the venue's UUID. Never 0, because 0 means "not a fill".
inline std::uint64_t hash_exec_id(std::string_view s) {
  std::uint64_t h = 1469598103934665603ull;
  for (const char c : s) { h ^= static_cast<unsigned char>(c); h *= 1099511628211ull; }
  h ^= h >> 30; h *= 0xbf58476d1ce4e5b9ull;
  h ^= h >> 27; h *= 0x94d049bb133111ebull;
  h ^= h >> 31;
  return h ? h : 1;
}

// Our OrderId if the link id is one of ours (plain decimal), else 0: placed by hand or by another tool.
inline OrderId own_order_id(std::string_view link) {
  OrderId id = 0;
  const auto [p, ec] = std::from_chars(link.data(), link.data() + link.size(), id);
  return !link.empty() && ec == std::errc{} && p == link.data() + link.size() ? id : 0;
}

enum class Entry : std::uint8_t {
  Report,   // `out` is filled
  Skip,     // carries nothing the engine needs
  Foreign,  // other symbol or an order that is not ours
  Bad,      // must have been understood but was not: treat as a stream fault
};

class BybitPrivateCodec {
 public:
  explicit BybitPrivateCodec(std::span<const InstrumentSpec> specs) : specs_(specs.begin(), specs.end()) {}

  int find(std::string_view symbol) const {
    for (std::size_t i = 0; i < specs_.size(); ++i) if (specs_[i].symbol == symbol) return static_cast<int>(i);
    return -1;
  }
  const InstrumentSpec& spec(std::size_t i) const { return specs_[i]; }
  std::size_t instruments() const { return specs_.size(); }

  // One element of an "execution" message or of GET /v5/execution/list (same fields). Executions on
  // our symbols that we did not order (manual trade, ADL, liquidation) are reported with id 0: the
  // position really changed, so risk and reconciliation must hear about it.
  Entry execution(const detail::dom::element& e, Nanos recv_ns, ExecReport& out) const {
    const int i = find(detail::jstr(e, "symbol"));
    if (i < 0) return Entry::Foreign;
    if (detail::jstr(e, "execType") == "Funding") return Entry::Skip;
    const InstrumentSpec& s = specs_[static_cast<std::size_t>(i)];
    std::int64_t px, qty, order_qty, leaves, t_ms;
    const std::string_view exec_id = detail::jstr(e, "execId");
    ExecReport r;
    if (exec_id.empty() || !side(e, r.side) || !parse_units(detail::jstr(e, "execPrice"), s.px_scale, px) ||
        !parse_units(detail::jstr(e, "execQty"), s.qty_scale, qty) || qty <= 0 || px > std::numeric_limits<Ticks>::max() ||
        !detail::jint(e, "execTime", t_ms) || !detail::jdouble(detail::jstr(e, "execFee"), r.fee))
      return Entry::Bad;
    r.id = own_order_id(detail::jstr(e, "orderLinkId"));
    if (parse_units(detail::jstr(e, "orderQty"), s.qty_scale, order_qty) && parse_units(detail::jstr(e, "leavesQty"), s.qty_scale, leaves) && order_qty >= leaves) {
      r.cum_qty = order_qty - leaves;
      r.leaves_qty = leaves;
    } else if (r.id != 0) {
      return Entry::Bad;
    } else {
      r.cum_qty = qty;
    }
    detail::dom::array extra;  // tax-like surcharges in some jurisdictions; they cost money too
    if (e["extraFees"].get_array().get(extra) == simdjson::SUCCESS)
      for (const auto x : extra)
        if (double fee; detail::jdouble(detail::jstr(x, "fee"), fee)) r.fee += fee;
    r.exec_id = hash_exec_id(exec_id);
    r.instr = static_cast<InstrId>(i);
    r.type = ExecType::Fill;
    r.maker = detail::jbool(e, "isMaker");
    r.last_px = static_cast<Ticks>(px);
    r.last_qty = qty;
    r.exch_ns = t_ms * kMilli;
    r.recv_ns = recv_ns;
    out = r;
    return Entry::Report;
  }

  // One element of an "order" message. Fills are taken from the execution topic only; here they would
  // lack price and fee.
  Entry order(const detail::dom::element& e, Nanos recv_ns, ExecReport& out) const {
    const int i = find(detail::jstr(e, "symbol"));
    const OrderId id = own_order_id(detail::jstr(e, "orderLinkId"));
    if (i < 0 || id == 0) return Entry::Foreign;
    const InstrumentSpec& s = specs_[static_cast<std::size_t>(i)];
    ExecReport r;
    r.id = id;
    r.instr = static_cast<InstrId>(i);
    r.recv_ns = recv_ns;
    std::int64_t t_ms, cum, qty;
    if (!side(e, r.side) || !detail::jint(e, "updatedTime", t_ms) || !parse_units(detail::jstr(e, "cumExecQty"), s.qty_scale, cum) ||
        !parse_units(detail::jstr(e, "qty"), s.qty_scale, qty))
      return Entry::Bad;
    r.exch_ns = t_ms * kMilli;
    r.cum_qty = cum;
    const std::string_view status = detail::jstr(e, "orderStatus");
    const VenueReason why = reason_from_text(detail::jstr(e, "rejectReason"));
    if (status == "New") {
      r.type = ExecType::Ack;
      r.leaves_qty = qty - cum;
    } else if (status == "PartiallyFilled") {
      return Entry::Skip;
    } else if (status == "Filled") {
      // A second Filled message with a "does not exist" reason answers a cancel that came too late.
      if (why != VenueReason::UnknownOrder) return Entry::Skip;
      r.type = ExecType::CancelReject;
      r.reason = why;
    } else if (status == "Rejected" || (status == "Cancelled" && why == VenueReason::PostOnlyWouldCross && cum == 0)) {
      // The venue describes a crossing post-only order as cancelled; it never rested, so it is a reject.
      r.type = ExecType::Reject;
      r.reason = why == VenueReason::None ? VenueReason::Other : why;
    } else if (status == "Cancelled" || status == "PartiallyFilledCanceled" || status == "Deactivated") {
      r.type = ExecType::Cancelled;
      r.reason = why;
    } else {
      return Entry::Bad;  // conditional-order states cannot occur for orders we create
    }
    out = r;
    return Entry::Report;
  }

  // Open order from GET /v5/order/realtime.
  Entry open_order(const detail::dom::element& e, OpenOrderInfo& out) const {
    const int i = find(detail::jstr(e, "symbol"));
    if (i < 0) return Entry::Foreign;
    const InstrumentSpec& s = specs_[static_cast<std::size_t>(i)];
    out.id = own_order_id(detail::jstr(e, "orderLinkId"));
    if (out.id == 0) return Entry::Bad;  // an order on our instrument that we cannot name
    std::int64_t px;
    out.instr = static_cast<InstrId>(i);
    if (!side(e, out.side) || !parse_units(detail::jstr(e, "price"), s.px_scale, px) || px > std::numeric_limits<Ticks>::max() ||
        !parse_units(detail::jstr(e, "qty"), s.qty_scale, out.qty) || !parse_units(detail::jstr(e, "cumExecQty"), s.qty_scale, out.cum_qty))
      return Entry::Bad;
    out.px = static_cast<Ticks>(px);
    return Entry::Report;
  }

  // Signed position from GET /v5/position/list. Hedge mode (positionIdx != 0) is Bad: two opposite
  // positions in one instrument do not fit a single signed number.
  Entry position(const detail::dom::element& e, InstrId& instr, Lots& signed_qty) const {
    const int i = find(detail::jstr(e, "symbol"));
    std::int64_t idx = -1, size;
    if (i < 0) return Entry::Foreign;
    if (!detail::jint(e, "positionIdx", idx) || idx != 0 || !parse_units(detail::jstr(e, "size"), specs_[static_cast<std::size_t>(i)].qty_scale, size)) return Entry::Bad;
    Side sd = Side::Buy;
    if (size != 0 && !side(e, sd)) return Entry::Bad;
    instr = static_cast<InstrId>(i);
    signed_qty = sign(sd) * size;
    return Entry::Report;
  }

 private:
  static bool side(const detail::dom::element& e, Side& out) {
    const std::string_view s = detail::jstr(e, "side");
    out = s == "Sell" ? Side::Sell : Side::Buy;
    return s == "Sell" || s == "Buy";
  }
  std::vector<InstrumentSpec> specs_;
};

}  // namespace hft::net
