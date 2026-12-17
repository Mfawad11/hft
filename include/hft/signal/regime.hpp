// Market regime detection: a set of independent flags with hysteresis, computed from the feature
// vector. Flags rather than one exclusive label, because a market can be volatile and illiquid at
// once and different strategies care about different conditions.
//
// Trending / mean reverting. Kaufman's efficiency ratio ER = |net move| / path length is high in a
// trend, but its value for a pure random walk is about 1/sqrt(number of moves) and so depends on
// how often the price moves: a fixed threshold on ER would mostly detect activity. The flags
// therefore compare ER^2 with its expectation for uncorrelated moves, sum(r^2)/path^2. The path
// cancels and leaves the variance ratio VR = E[(sum r)^2] / E[sum r^2] over 10 s windows of 1 s
// returns: 1 for a martingale whatever the activity, above 1 when trending, below 1 when reverting.
// With 300 s smoothing its standard error for Gaussian returns is about 0.14 (Lo-MacKinlay), more for
// sparse jumps, so the default entry thresholds 0.6 and 1.4 sit near three standard errors at best.
// The raw ER is reported for information.
#pragma once
#include <array>
#include <cmath>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "hft/core/config.hpp"
#include "hft/strategy/strategy.hpp"

namespace hft {

inline constexpr std::size_t kNumRegimeFlags = 9;
// Index i names flag bit i of RegimeFlag.
inline constexpr std::array<const char*, kNumRegimeFlags> kRegimeFlagNames = {
    "warmup", "high_vol", "low_vol", "trending", "mean_reverting", "illiquid", "wide_spread", "liquidity_shock", "abnormal"};

// "abnormal,liquidity_shock" -> bit mask. "none" is the explicit empty set.
inline std::uint16_t parse_regime_mask(const std::vector<std::string>& names) {
  std::uint16_t mask = 0;
  for (const std::string& n : names) {
    if (n == "none") continue;
    std::size_t i = 0;
    while (i < kNumRegimeFlags && n != kRegimeFlagNames[i]) ++i;
    if (i == kNumRegimeFlags) throw std::runtime_error("unknown regime flag: " + n);
    mask = static_cast<std::uint16_t>(mask | (1u << i));
  }
  return mask;
}

// Single label for display, most severe condition first.
inline const char* regime_label(const RegimeState& r) {
  struct Entry { std::uint16_t flag; const char* label; };
  constexpr Entry order[] = {
      {kRegimeWarmup, "Warmup"}, {kRegimeAbnormal, "Abnormal"}, {kRegimeLiquidityShock, "LiquidityShock"},
      {kRegimeIlliquid, "Illiquid"}, {kRegimeWideSpread, "WideSpread"}, {kRegimeHighVol, "HighVol"},
      {kRegimeTrending, "Trending"}, {kRegimeMeanReverting, "MeanReverting"}, {kRegimeLowVol, "LowVol"}};
  for (const Entry& e : order) if (r.any(e.flag)) return e.label;
  return "Normal";
}

struct RegimeConfig {
  double high_vol_enter = 2.0, high_vol_exit = 1.5;        // VolRatio
  double low_vol_enter = 0.5, low_vol_exit = 0.7;
  double trending_enter = 1.4, trending_exit = 1.2;        // 10 s variance ratio
  double mean_reverting_enter = 0.6, mean_reverting_exit = 0.8;
  double illiquid_enter = 0.4, illiquid_exit = 0.6;        // DepthRatio
  double wide_spread_enter = 1.8, wide_spread_exit = 1.4;  // SpreadRatio
  double shock_ratio = 0.5;                                // depth / its own 10 s mean
  double shock_hold_s = 5;
  double abnormal_vol_ratio = 5;                           // VolRatio
  double abnormal_rate_ratio = 15;                         // trade rate / its 600 s mean ...
  double abnormal_min_rate = 20;                           // ... and above this many trades/s
  double abnormal_hold_s = 30;
  double efficiency_smooth_s = 300;

  static RegimeConfig from_config(const Config& c) {
    RegimeConfig r;
    const auto get = [&](const char* key, double& v) { v = c.num(std::string("regime.") + key, v); };
    get("high_vol_enter", r.high_vol_enter); get("high_vol_exit", r.high_vol_exit);
    get("low_vol_enter", r.low_vol_enter); get("low_vol_exit", r.low_vol_exit);
    get("trending_enter", r.trending_enter); get("trending_exit", r.trending_exit);
    get("mean_reverting_enter", r.mean_reverting_enter); get("mean_reverting_exit", r.mean_reverting_exit);
    get("illiquid_enter", r.illiquid_enter); get("illiquid_exit", r.illiquid_exit);
    get("wide_spread_enter", r.wide_spread_enter); get("wide_spread_exit", r.wide_spread_exit);
    get("shock_ratio", r.shock_ratio); get("shock_hold_s", r.shock_hold_s);
    get("abnormal_vol_ratio", r.abnormal_vol_ratio); get("abnormal_rate_ratio", r.abnormal_rate_ratio);
    get("abnormal_min_rate", r.abnormal_min_rate); get("abnormal_hold_s", r.abnormal_hold_s);
    get("efficiency_smooth_s", r.efficiency_smooth_s);
    r.validate();
    return r;
  }
  void validate() const {
    const bool ordered = high_vol_enter >= high_vol_exit && low_vol_enter <= low_vol_exit && trending_enter >= trending_exit &&
                         mean_reverting_enter <= mean_reverting_exit && illiquid_enter <= illiquid_exit &&
                         wide_spread_enter >= wide_spread_exit;
    if (!ordered) throw std::runtime_error("regime: every exit threshold must lie on the calm side of its enter threshold");
    if (low_vol_exit > high_vol_exit || mean_reverting_exit > trending_exit)
      throw std::runtime_error("regime: opposite regimes overlap");
    if (!(shock_ratio > 0 && shock_ratio < 1) || !(efficiency_smooth_s >= 10) || !(abnormal_min_rate >= 0) ||
        !(shock_hold_s >= 0) || !(abnormal_hold_s >= 0))
      throw std::runtime_error("regime: parameter out of range");
  }
};

class RegimeDetector {
 public:
  explicit RegimeDetector(const RegimeConfig& cfg)
      : cfg_(cfg), step_(std::exp(-1.0 / cfg.efficiency_smooth_s)), log_min_rate_(std::log1p(cfg.abnormal_min_rate)) {
    cfg_.validate();
  }

  // One call per decision, with non-decreasing f.exch_ns. An invalid vector yields Warmup alone.
  const RegimeState& update(const FeatureVector& f) {
    const Nanos now = f.exch_ns;
    if (last_ > 0 && now > last_) account(std::min(now - last_, kMaxCredit));
    last_ = std::max(last_, now);
    if (!f.valid) {
      state_ = {};
      primed_ = false;
      return state_;
    }
    if (!primed_) prime(f, now);
    sample_efficiency(f[F::Ret1sBps], now);

    const double depth = f[F::DepthRatio];
    if (now - t_ >= kMeanStep) {
      const double dt = static_cast<double>(now - t_) * 1e-9;
      const double a10 = std::exp(-dt / 10), a600 = std::exp(-dt / 600);
      depth10_ = a10 * depth10_ + (1 - a10) * held_depth_;
      rate600_ = a600 * rate600_ + (1 - a600) * held_rate_;
      hold(f, now);
    }
    if (depth < cfg_.shock_ratio * depth10_) shock_until_ = now + seconds(cfg_.shock_hold_s);
    bool abnormal = f[F::VolRatio] > cfg_.abnormal_vol_ratio;
    if (f[F::LogTradeRate] > log_min_rate_) abnormal |= std::expm1(f[F::LogTradeRate]) > cfg_.abnormal_rate_ratio * rate600_;
    if (abnormal) abnormal_until_ = now + seconds(cfg_.abnormal_hold_s);

    const std::uint16_t was = state_.flags;
    std::uint16_t flags = 0;
    const auto above = [&](std::uint16_t flag, double x, double enter, double exit) {
      if (x > ((was & flag) ? exit : enter)) flags |= flag;
    };
    const auto below = [&](std::uint16_t flag, double x, double enter, double exit) {
      if (x < ((was & flag) ? exit : enter)) flags |= flag;
    };
    above(kRegimeHighVol, f[F::VolRatio], cfg_.high_vol_enter, cfg_.high_vol_exit);
    below(kRegimeLowVol, f[F::VolRatio], cfg_.low_vol_enter, cfg_.low_vol_exit);
    if (samples_ >= kMinSamples && var_sum_ > 0) {
      const double vr = net_sq_ / var_sum_;
      above(kRegimeTrending, vr, cfg_.trending_enter, cfg_.trending_exit);
      below(kRegimeMeanReverting, vr, cfg_.mean_reverting_enter, cfg_.mean_reverting_exit);
    }
    below(kRegimeIlliquid, depth, cfg_.illiquid_enter, cfg_.illiquid_exit);
    above(kRegimeWideSpread, f[F::SpreadRatio], cfg_.wide_spread_enter, cfg_.wide_spread_exit);
    if (now < shock_until_) flags |= kRegimeLiquidityShock;
    if (now < abnormal_until_) flags |= kRegimeAbnormal;
    state_.flags = flags;
    state_.efficiency = path_ > 0 ? net_abs_ / path_ : 0;
    return state_;
  }

  const RegimeState& state() const { return state_; }
  double variance_ratio() const { return var_sum_ > 0 ? net_sq_ / var_sum_ : 1; }

  // Exchange-time seconds spent with each flag set (index = bit), with no flag at all, and in total.
  // Flags overlap, so the entries do not add up to the total.
  const std::array<double, kNumRegimeFlags>& occupancy_seconds() const { return occupancy_; }
  double normal_seconds() const { return normal_s_; }
  double total_seconds() const { return total_s_; }

 private:
  static constexpr std::size_t kWindow = 10;      // 1 s returns per efficiency window
  static constexpr std::uint64_t kMinSamples = 60;
  static constexpr Nanos kMaxCredit = 10 * kSecond;  // silence is not evidence of a regime
  static constexpr Nanos kMeanStep = 100 * kMilli;   // keeps exponentials off the per-message path
  static Nanos seconds(double s) { return static_cast<Nanos>(s * 1e9); }

  void prime(const FeatureVector& f, Nanos now) {
    primed_ = true;
    hold(f, now);
    depth10_ = held_depth_;
    rate600_ = held_rate_;
    second_ = now / kSecond;
    in_window_ = 0;
  }
  void hold(const FeatureVector& f, Nanos now) {
    held_depth_ = f[F::DepthRatio];
    held_rate_ = std::expm1(f[F::LogTradeRate]);
    t_ = now;
  }

  // Takes Ret1sBps once per exchange-time second, which makes the samples (nearly) non-overlapping.
  void sample_efficiency(double ret, Nanos now) {
    const std::int64_t k = now / kSecond;
    if (k <= second_) return;
    if (k - second_ > 1) in_window_ = 0;  // a missed second would leave a hole in the window
    second_ = k;
    window_[head_++ % kWindow] = ret;
    if (++in_window_ < kWindow) return;
    double net = 0, path = 0, sq = 0;
    for (const double r : window_) { net += r; path += std::abs(r); sq += r * r; }
    const auto blend = [&](double& mean, double x) { mean = step_ * mean + (1 - step_) * x; };
    blend(net_sq_, net * net);
    blend(var_sum_, sq);
    blend(net_abs_, std::abs(net));
    blend(path_, path);
    ++samples_;
  }

  void account(Nanos dt) {
    const double s = static_cast<double>(dt) * 1e-9;
    total_s_ += s;
    if (state_.flags == 0) normal_s_ += s;
    for (std::size_t i = 0; i < kNumRegimeFlags; ++i) if (state_.flags >> i & 1) occupancy_[i] += s;
  }

  RegimeConfig cfg_;
  double step_, log_min_rate_;
  RegimeState state_;
  bool primed_ = false;
  Nanos last_ = 0, t_ = 0, shock_until_ = 0, abnormal_until_ = 0;
  double depth10_ = 0, held_depth_ = 0, rate600_ = 0, held_rate_ = 0;
  std::int64_t second_ = 0;
  std::array<double, kWindow> window_{};
  std::size_t head_ = 0, in_window_ = 0;
  std::uint64_t samples_ = 0;
  double net_sq_ = 0, var_sum_ = 0, net_abs_ = 0, path_ = 0;
  std::array<double, kNumRegimeFlags> occupancy_{};
  double normal_s_ = 0, total_s_ = 0;
};

}  // namespace hft
