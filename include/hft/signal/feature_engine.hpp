// Incremental feature computation for one traded instrument (the "follower"), optionally informed by
// a more liquid leader. The features are defined in feature_ids.hpp; this file is how they are kept
// up to date without allocation and without revisiting history.
//
// Model of time. Messages arrive in local-time order, which is not exchange-time order (a trade is
// published before the book update that contains it). Each group of state therefore has its own
// exchange-time clock that only moves forward: a late message is applied with dt = 0.
//
// snapshot() never changes state. Reading the features more often, or not at all, cannot alter later
// values, so a research dump on a 1 s grid and a live engine reading on every event agree exactly.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>

#include "hft/core/config.hpp"
#include "hft/md/book.hpp"
#include "hft/signal/feature_ids.hpp"

namespace hft {

struct FeatureConfig {
  double beta = 1.0;                  // elasticity of the follower to the leader (dislocation features)
  Nanos warmup = 600 * kSecond;       // from the first valid book (and leader price) to the first valid vector
  Nanos rewarm = 30 * kSecond;        // after a short gap: refills the 10 s sums and return windows
  Nanos own_silence = 10 * kSecond;   // no book update for longer: vector invalid, resumption is a gap
  // Same for the leader. With trades only, silence is normal: BTCUSDT went up to 34 s without a visible
  // trade in ten days. A dead connection is announced by a Disconnect message, not by this limit.
  Nanos leader_silence = 60 * kSecond;
  Nanos long_gap = 120 * kSecond;     // a gap longer than this discards slow averages: full warm-up again

  void validate() const {
    if (!std::isfinite(beta)) throw std::runtime_error("features.beta must be finite");
    if (rewarm < 10 * kSecond) throw std::runtime_error("features.rewarm_s must cover the 10 s windows");
    if (warmup < rewarm) throw std::runtime_error("features.warmup_s must be >= features.rewarm_s");
    if (own_silence <= 0 || leader_silence <= 0 || long_gap < std::max(own_silence, leader_silence))
      throw std::runtime_error("features: need 0 < own_silence_s, leader_silence_s <= long_gap_s");
  }
  // Reads features.*; features.beta_<SYMBOL> overrides features.beta for one instrument.
  static FeatureConfig from_config(const Config& c, const std::string& symbol) {
    FeatureConfig f;
    const auto secs = [&](const char* key, Nanos dflt) {
      return static_cast<Nanos>(c.num(std::string("features.") + key, static_cast<double>(dflt) * 1e-9) * 1e9);
    };
    f.beta = c.num("features.beta", f.beta);
    f.beta = c.num("features.beta_" + symbol, f.beta);
    f.warmup = secs("warmup_s", f.warmup);
    f.rewarm = secs("rewarm_s", f.rewarm);
    f.own_silence = secs("own_silence_s", f.own_silence);
    f.leader_silence = secs("leader_silence_s", f.leader_silence);
    f.long_gap = secs("long_gap_s", f.long_gap);
    f.validate();
    return f;
  }
};

namespace detail {

// exp(-x), x >= 0. Updates are milliseconds apart and time constants are up to 600 s, so x is
// usually tiny; below 0.02 this polynomial is within 1e-13 and avoids the library call.
inline double exp_neg(double x) {
  if (x < 0.02) return 1 - x * (1 - x * (1.0 / 2 - x * (1.0 / 6 - x * (1.0 / 24 - x / 120))));
  return std::exp(-x);
}

// All decay factors for one elapsed interval, derived from a single exponential by powers:
// exp(-dt/60) = exp(-dt/600)^10 and so on. The relative error stays below 1e-10.
struct Decays {
  double d1 = 1, d5 = 1, d10 = 1, d60 = 1, d600 = 1;
  static Decays over(Nanos dt) {
    Decays d;
    if (dt <= 0) return d;
    d.d600 = exp_neg(static_cast<double>(dt) * 1e-9 / 600.0);
    const double p2 = d.d600 * d.d600, p5 = p2 * p2 * d.d600;
    d.d60 = p5 * p5;
    const double q3 = d.d60 * d.d60 * d.d60;
    d.d10 = q3 * q3;
    d.d5 = d.d10 * d.d10;
    const double r2 = d.d5 * d.d5;
    d.d1 = r2 * r2 * d.d5;
    return d;
  }
};

// Time-weighted exponential mean of a piecewise-constant signal. advance(a, held) accounts for an
// interval with decay factor `a` during which the signal had the value `held`. Normalising by the
// accumulated weight removes the start-up bias towards the first observation.
struct TwMean {
  double num = 0, den = 0;
  void advance(double a, double held) {
    num = a * num + (1 - a) * held;
    den = a * den + (1 - a);
  }
  double after(double a, double held) const {
    const double d = a * den + (1 - a);
    return d > 0 ? (a * num + (1 - a) * held) / d : held;
  }
};

// Change points of a piecewise-constant price, at most one per 10 ms bucket (the last one, with its
// true timestamp), so 2048 entries always cover the 10 s window. Lookups return the last price known
// at or before t: never interpolated, never from after t, at worst one bucket stale.
class PriceHistory {
 public:
  void clear() { n_ = 0; }
  void push(Nanos t, double px) {
    if (n_ > 0) {
      Pt& last = pt(n_ - 1);
      if (t < last.t) t = last.t;
      if (t / kBucket == last.t / kBucket && n_ - oldest() > 1) { last = {t, px}; return; }
    }
    pt(n_++) = {t, px};
  }
  // `hint` caches the previous position; it only affects speed. Returns 0 if history starts after t.
  double at(Nanos t, std::uint64_t& hint) const {
    if (n_ == 0) return 0;
    std::uint64_t i = std::clamp(hint, oldest(), n_ - 1);
    while (i + 1 < n_ && pt(i + 1).t <= t) ++i;
    while (i > oldest() && pt(i).t > t) --i;
    hint = i;
    return pt(i).t <= t ? pt(i).px : 0;
  }

 private:
  struct Pt { Nanos t; double px; };
  static constexpr std::size_t kCap = 2048;
  static constexpr Nanos kBucket = 10 * kMilli;
  std::uint64_t oldest() const { return n_ > kCap ? n_ - kCap : 0; }
  Pt& pt(std::uint64_t i) { return ring_[i & (kCap - 1)]; }
  const Pt& pt(std::uint64_t i) const { return ring_[i & (kCap - 1)]; }
  std::uint64_t n_ = 0;
  std::array<Pt, kCap> ring_{};
};

// EWMA of squared 1 s returns on whole exchange-time seconds. Seconds without an update have a zero
// return, so a quiet market correctly reads as low volatility rather than as missing data.
class SampledVol {
 public:
  void anchor(Nanos t, double mid) { k_ = t / kSecond; mid_ = mid; }
  // Accounts for every second boundary up to t. `mid` is the mid that prevailed until t.
  void roll(Nanos t, double mid) {
    const std::int64_t k = t / kSecond;
    if (k <= k_) return;
    const double r = (mid / mid_ - 1) * 1e4;
    fast_.advance(kA30, r * r);
    slow_.advance(kA600, r * r);
    if (const auto quiet = static_cast<double>(k - k_ - 1); quiet > 0) {
      fast_.advance(exp_neg(quiet / 30.0), 0);
      slow_.advance(exp_neg(quiet / 600.0), 0);
    }
    k_ = k;
    mid_ = mid;
  }
  bool due(Nanos t) const { return t / kSecond > k_; }
  double fast() const { return std::sqrt(fast_.after(1, 0)); }
  double slow() const { return std::sqrt(slow_.after(1, 0)); }

 private:
  static inline const double kA30 = std::exp(-1.0 / 30), kA600 = std::exp(-1.0 / 600);
  std::int64_t k_ = 0;
  double mid_ = 0;
  TwMean fast_, slow_;
};

}  // namespace detail

class FeatureEngine {
 public:
  static constexpr std::size_t kOfiLevels = 5;
  static constexpr std::size_t kCentroidLevels = 20;

  // `leader` may be null: leader features are then 0 and do not affect validity.
  FeatureEngine(const FeatureConfig& cfg, const InstrumentSpec& own, const InstrumentSpec* leader)
      : cfg_(cfg), has_leader_(leader != nullptr) {
    cfg_.validate();
    if (leader && leader->symbol == own.symbol) throw std::runtime_error("an instrument cannot lead itself: " + own.symbol);
  }

  // Call after every own book update, including those that left the book invalid.
  void on_book(const L2Book& book, Nanos exch_ns) {
    if (!book.valid()) { on_gap(); return; }
    const double mid = book.mid();
    bool comparable = true;  // is the stored previous book the immediate predecessor of this one?
    if (!own_.started) {
      begin_own(exch_ns, mid);
      comparable = false;
    } else if (!own_.book_ok || exch_ns - own_.last_book > cfg_.own_silence) {
      resume_own(exch_ns, mid);
      comparable = false;
    } else {
      advance_own(exch_ns);
      vol_.roll(exch_ns, own_.mid);
    }
    own_.book_ok = true;
    own_.last_book = std::max(own_.last_book, exch_ns);
    scan_book(book, mid, comparable);
    if (mid != own_.mid || !comparable) {
      hist_.push(exch_ns, mid);
      basis_changes_at(exch_ns);
      own_.mid = mid;
      own_.ln = std::log(mid);
      refresh_basis();
    }
  }

  void on_trade(const MdMsg& m) {
    if ((m.h.flags & kFlagRpi) || !own_.started) return;
    advance_own(m.h.exch_ns);
    const double q = sign(m.aggressor()) * static_cast<double>(m.levels[0].qty);
    own_.tfi1 += q;
    own_.tfi10 += q;
    own_.trades10 += 1;
  }

  void on_leader_book(const L2Book& book) {
    if (has_leader_ && book.valid()) leader_price(book.mid(), book.exch_ns());
  }

  void on_leader_trade(const MdMsg& m) {
    if (!has_leader_ || (m.h.flags & kFlagRpi)) return;
    const double px = m.levels[0].px;
    leader_price(px, m.h.exch_ns);
    advance_leader(m.h.exch_ns);
    lead_.flow1 += sign(m.aggressor()) * px * static_cast<double>(m.levels[0].qty);
  }

  // Explicit feed-loss notifications (disconnects). Sequence gaps arrive through on_book.
  void on_gap() { own_.book_ok = false; }
  void on_leader_gap() { lead_.gap = true; }

  // Features as of exchange time `exch_now`, normally the newest exchange timestamp seen on any
  // feed. The reference stays valid until the next call.
  const FeatureVector& snapshot(Nanos exch_now) {
    FeatureVector& o = out_;
    o.exch_ns = std::max(exch_now, own_.last_book);
    if (!own_.started) {
      o.v.fill(0);
      o.valid = false;
      return o;
    }
    const detail::Decays d = detail::Decays::over(exch_now - own_.t);
    const double inv_touch = 1 / own_.touch60.after(d.d60, own_.touch);
    o[F::SpreadTicks] = own_.spread;
    o[F::ImbL1] = own_.imb1;
    o[F::ImbL5] = own_.imb5;
    o[F::MicroDevBps] = 0.5 * own_.spread * own_.imb1 / own_.mid * 1e4;
    o[F::Ofi1s] = own_.ofi1 * d.d1 * inv_touch;
    o[F::Ofi10s] = own_.ofi10 * d.d10 * inv_touch;
    o[F::Mlofi5s] = own_.mlofi5 * d.d5 / own_.depth60.after(d.d60, own_.depth);
    o[F::Tfi1s] = own_.tfi1 * d.d1 * inv_touch;
    o[F::Tfi10s] = own_.tfi10 * d.d10 * inv_touch;
    o[F::LogTradeRate] = std::log1p(own_.trades10 * d.d10 * 0.1);
    o[F::DepthRatio] = own_.depth / own_.depth600.after(d.d600, own_.depth);
    o[F::SpreadRatio] = own_.spread / own_.spread600.after(d.d600, own_.spread);
    o[F::CentroidSkew] = own_.skew;
    o[F::Migration5s] = own_.mig5 * d.d5;
    o[F::Ret1sBps] = change_bps(own_.mid, hist_.at(exch_now - kSecond, hint1_));
    o[F::Ret10sBps] = change_bps(own_.mid, hist_.at(exch_now - 10 * kSecond, hint10_));

    double fast, slow;
    if (vol_.due(exch_now)) {
      detail::SampledVol v = vol_;
      v.roll(exch_now, own_.mid);
      fast = v.fast();
      slow = v.slow();
    } else {
      fast = vol_.fast();
      slow = vol_.slow();
    }
    o[F::VolFastBps] = fast;
    o[F::VolRatio] = slow > 0 ? fast / slow : 1.0;

    bool ok = own_.book_ok && exch_now >= own_.ready_at && exch_now - own_.last_book <= cfg_.own_silence;
    if (has_leader_) {
      snapshot_leader(exch_now, o);
      ok = ok && lead_.started && !lead_.gap && exch_now >= lead_.ready_at && exch_now - lead_.px_t <= cfg_.leader_silence;
    }
    // x*0 is 0 for every finite x and NaN otherwise: a single bad input disables the whole vector.
    double finite = 0;
    for (const double x : o.v) finite += x * 0.0;
    o.valid = ok && finite == 0;
    return o;
  }

  void reset() {
    own_ = {};
    lead_ = {};
    basis_ = {};
    vol_ = {};
    hist_.clear();
    lead_hist_.clear();
  }

 private:
  // Own-instrument state. Clock `t` covers the decayed sums and the time-weighted means.
  struct Own {
    bool started = false, book_ok = false;
    Nanos t = 0, last_book = 0, ready_at = 0;
    double ofi1 = 0, ofi10 = 0, mlofi5 = 0, mig5 = 0, tfi1 = 0, tfi10 = 0, trades10 = 0;
    detail::TwMean touch60, depth60, depth600, spread600;
    double touch = 0, depth = 0, spread = 0;  // per-side averages in lots; spread in ticks
    double imb1 = 0, imb5 = 0, skew = 0, cb = 0, ca = 0;
    double mid = 0, ln = 0;                   // ticks
  };
  struct Leader {
    bool started = false, gap = false;
    Nanos t = 0, px_t = 0, ready_at = 0;
    double px = 0, ln = 0, flow1 = 0;
    detail::TwMean abs600;
  };
  // y = ln(own mid) - beta * ln(leader). The leader-implied fair value is the y that has prevailed
  // on average, so the dislocation is mean(y) - y: positive when the leader has run ahead.
  struct Basis {
    bool started = false;
    Nanos t = 0;
    double y = 0;
    detail::TwMean m60, m600;
  };
  struct PrevSide {
    std::array<Ticks, kOfiLevels> key{};
    std::array<double, kOfiLevels> qty{};
  };
  struct SideScan { double q1 = 0, q5 = 0, centroid = 0, e1 = 0, e5 = 0; };

  static double change_bps(double now, double then) { return then > 0 ? (now / then - 1) * 1e4 : 0; }

  void begin_own(Nanos t, double mid) {
    own_ = {};
    own_.started = true;
    own_.t = own_.last_book = t;
    own_.ready_at = t + cfg_.warmup;
    vol_ = {};
    vol_.anchor(t, mid);
    hist_.clear();
    basis_ = {};
  }

  // Sums and return windows have missed events and restart; slow averages are frozen across the gap
  // because nothing is known about it, unless it was so long that they no longer mean anything.
  void resume_own(Nanos t, double mid) {
    if (t - own_.last_book > cfg_.long_gap) { begin_own(t, mid); return; }
    basis_changes_at(t);
    own_.ofi1 = own_.ofi10 = own_.mlofi5 = own_.mig5 = own_.tfi1 = own_.tfi10 = own_.trades10 = 0;
    own_.t = std::max(own_.t, t);
    own_.ready_at = std::max(own_.ready_at, t + cfg_.rewarm);
    vol_.anchor(t, mid);
    hist_.clear();
  }

  void advance_own(Nanos t) {
    if (t <= own_.t) return;
    const detail::Decays d = detail::Decays::over(t - own_.t);
    own_.ofi1 *= d.d1;
    own_.ofi10 *= d.d10;
    own_.mlofi5 *= d.d5;
    own_.mig5 *= d.d5;
    own_.tfi1 *= d.d1;
    own_.tfi10 *= d.d10;
    own_.trades10 *= d.d10;
    own_.touch60.advance(d.d60, own_.touch);
    own_.depth60.advance(d.d60, own_.depth);
    own_.depth600.advance(d.d600, own_.depth);
    own_.spread600.advance(d.d600, own_.spread);
    own_.t = t;
  }

  // One pass over the 20 best levels of a side: sums, centroid and per-level order flow. Keys are
  // px for bids and -px for asks, so "larger key" means "better price" on both sides.
  //
  // Order flow of a level (Cont, Kukanov, Stoikov 2014): price improved -> all displayed size is new
  // (+q); unchanged -> the size difference; worsened -> the old size is gone (-q_prev).
  static SideScan scan_side(const BookSide& side, Ticks mul, double mid, PrevSide& prev) {
    SideScan r;
    double sum = 0, moment = 0;
    const std::size_t n = std::min(side.size(), kCentroidLevels);
    std::size_t i = 0;
    for (; i < kOfiLevels; ++i) {
      Ticks key = std::numeric_limits<Ticks>::min();  // a missing level is infinitely bad and empty
      double q = 0;
      if (i < n) {
        const Level l = side.at(i);
        key = l.px * mul;
        q = l.qty;
        sum += q;
        moment += q * std::abs(l.px - mid);
      }
      const double e = (key >= prev.key[i] ? q : 0.0) - (key <= prev.key[i] ? prev.qty[i] : 0.0);
      prev.key[i] = key;
      prev.qty[i] = q;
      r.q5 += q;
      r.e5 += e;
      if (i == 0) { r.q1 = q; r.e1 = e; }
    }
    for (; i < n; ++i) {
      const Level l = side.at(i);
      sum += l.qty;
      moment += l.qty * std::abs(l.px - mid);
    }
    r.centroid = moment / sum;  // a valid book has a non-empty touch on both sides
    return r;
  }

  void scan_book(const L2Book& book, double mid, bool comparable) {
    const Ticks old_bid = prev_[0].key[0], old_ask = prev_[1].key[0];
    const SideScan b = scan_side(book.bids(), 1, mid, prev_[0]);
    const SideScan a = scan_side(book.asks(), -1, mid, prev_[1]);
    const double width = a.centroid + b.centroid;
    if (comparable) {
      const double e1 = b.e1 - a.e1;
      own_.ofi1 += e1;
      own_.ofi10 += e1;
      own_.mlofi5 += b.e5 - a.e5;
      // Only with both touches in place: otherwise every distance shifts mechanically with the mid.
      if (old_bid == prev_[0].key[0] && old_ask == prev_[1].key[0])
        own_.mig5 += ((a.centroid - own_.ca) - (b.centroid - own_.cb)) / width;
    }
    own_.ca = a.centroid;
    own_.cb = b.centroid;
    own_.skew = (a.centroid - b.centroid) / width;
    own_.spread = static_cast<double>(book.ask().px) - book.bid().px;
    own_.touch = 0.5 * (b.q1 + a.q1);
    own_.depth = 0.5 * (b.q5 + a.q5);
    own_.imb1 = (b.q1 - a.q1) / (b.q1 + a.q1);
    own_.imb5 = (b.q5 - a.q5) / (b.q5 + a.q5);
  }

  // Newest observation wins, whether it is a trade or a mid.
  void leader_price(double px, Nanos t) {
    if (!lead_.started) {
      begin_leader(t);
    } else if (t < lead_.px_t) {
      return;
    } else if (lead_.gap || t - lead_.px_t > cfg_.leader_silence) {
      resume_leader(t);
    }
    if (px != lead_.px) {
      basis_changes_at(t);  // still judged against the previous px_t
      lead_.px_t = t;
      lead_.px = px;
      lead_.ln = std::log(px);
      lead_hist_.push(t, px);
      refresh_basis();
    }
    lead_.px_t = t;
  }
  void begin_leader(Nanos t) {
    lead_ = {};
    lead_.started = true;
    lead_.t = t;
    lead_.ready_at = t + cfg_.warmup;
    lead_hist_.clear();
    basis_ = {};
  }
  void resume_leader(Nanos t) {
    if (t - lead_.px_t > cfg_.long_gap) { begin_leader(t); return; }
    basis_changes_at(t);
    lead_.gap = false;
    lead_.px = 0;  // forces a fresh history entry even if the price did not change
    lead_.flow1 = 0;
    lead_.t = std::max(lead_.t, t);
    lead_.ready_at = std::max(lead_.ready_at, t + cfg_.rewarm);
    lead_hist_.clear();
  }

  // The flow decays with 1 s between trades while its absolute value is averaged over 600 s. The
  // mean of a decaying exponential has a closed form, so long quiet intervals are not over-weighted:
  // integral of |S| e^(-s/1) (1/600) e^(-(dt-s)/600) ds = |S| (e^(-dt/600) - e^(-dt/1)) / (600 - 1).
  static void decay_flow(double& flow, detail::TwMean& mean_abs, Nanos dt) {
    const detail::Decays d = detail::Decays::over(dt);
    mean_abs.num = d.d600 * mean_abs.num + std::abs(flow) * (d.d600 - d.d1) / 599.0;
    mean_abs.den = d.d600 * mean_abs.den + (1 - d.d600);
    flow *= d.d1;
  }
  void advance_leader(Nanos t) {
    if (t <= lead_.t) return;
    decay_flow(lead_.flow1, lead_.abs600, t - lead_.t);
    lead_.t = t;
  }

  // Credits the current basis for the time it has prevailed; call before changing either price or
  // clearing a gap. Once a side has gone silent the basis is unknown, so the time after the last
  // message of that side is skipped instead of averaged.
  void basis_changes_at(Nanos t) {
    if (!basis_.started || t <= basis_.t) return;
    const bool live = own_.book_ok && !lead_.gap && t - own_.last_book <= cfg_.own_silence && t - lead_.px_t <= cfg_.leader_silence;
    const Nanos known = live ? t : std::min({t, own_.last_book, lead_.px_t});
    if (known > basis_.t) {
      const detail::Decays d = detail::Decays::over(known - basis_.t);
      basis_.m60.advance(d.d60, basis_.y);
      basis_.m600.advance(d.d600, basis_.y);
    }
    basis_.t = t;
  }
  void refresh_basis() {
    if (!has_leader_ || own_.mid <= 0 || lead_.px <= 0) return;
    basis_.y = own_.ln - cfg_.beta * lead_.ln;
    if (!basis_.started) {
      basis_.started = true;
      basis_.t = std::max(own_.last_book, lead_.px_t);
    }
  }

  void snapshot_leader(Nanos exch_now, FeatureVector& o) {
    o[F::LeaderRet1sBps] = change_bps(lead_.px, lead_hist_.at(exch_now - kSecond, lhint1_));
    o[F::LeaderRet10sBps] = change_bps(lead_.px, lead_hist_.at(exch_now - 10 * kSecond, lhint10_));
    double flow = lead_.flow1;
    detail::TwMean mean_abs = lead_.abs600;
    if (exch_now > lead_.t) decay_flow(flow, mean_abs, exch_now - lead_.t);
    o[F::LeaderTfi1s] = mean_abs.num > 0 ? flow * mean_abs.den / mean_abs.num : 0;
    const detail::Decays d = detail::Decays::over(exch_now - basis_.t);
    o[F::Disloc60s] = (basis_.m60.after(d.d60, basis_.y) - basis_.y) * 1e4;
    o[F::Disloc600s] = (basis_.m600.after(d.d600, basis_.y) - basis_.y) * 1e4;
  }

  FeatureConfig cfg_;
  bool has_leader_;
  Own own_;
  Leader lead_;
  Basis basis_;
  std::array<PrevSide, 2> prev_{};
  detail::SampledVol vol_;
  FeatureVector out_;
  std::uint64_t hint1_ = 0, hint10_ = 0, lhint1_ = 0, lhint10_ = 0;
  detail::PriceHistory hist_, lead_hist_;
};

}  // namespace hft
