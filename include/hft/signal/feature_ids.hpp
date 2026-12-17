// The single definition of the feature vector, shared by live trading, backtests, the research
// dump and model artifacts (which refer to features by name). Order may change; names may not.
//
// Parity: Odd features flip sign under a bid/ask mirror of the market; Even ones do not. One
// buy-side model therefore serves both sides: sell-side inputs negate the Odd features.
//
// Conventions: positive Odd value = upward pressure. Decays use exchange time. "dsum(x, T)" is the
// exponentially decayed sum S <- S*exp(-dt/T) + x; "ewma" the corresponding time-weighted mean.
#pragma once
#include <array>
#include <cstddef>
#include <string_view>

#include "hft/core/types.hpp"

namespace hft {

// X(Name, Parity)  definition
#define HFT_FEATURES(X)                                                                          \
  X(SpreadTicks, Even)     /* ask - bid in ticks */                                              \
  X(ImbL1, Odd)            /* (qb-qa)/(qb+qa) at the touch */                                    \
  X(ImbL5, Odd)            /* same over the 5 best levels of each side */                        \
  X(MicroDevBps, Odd)      /* (microprice-mid)/mid, bps */                                       \
  X(Ofi1s, Odd)            /* dsum of Cont-Kukanov-Stoikov L1 OFI, 1s, / ewma touch depth 60s */ \
  X(Ofi10s, Odd)           /* same, 10s */                                                       \
  X(Mlofi5s, Odd)          /* OFI summed over levels 1..5, 5s, / ewma 5-level depth 60s */       \
  X(Tfi1s, Odd)            /* dsum signed trade volume, 1s, / ewma touch depth 60s */            \
  X(Tfi10s, Odd)           /* same, 10s */                                                       \
  X(LogTradeRate, Even)    /* log1p(trades per second), 10s decay */                             \
  X(VolFastBps, Even)      /* sqrt(ewma of squared 1s mid returns), 30s decay, bps per sqrt(s) */\
  X(VolRatio, Even)        /* VolFast / VolSlow(600s) */                                         \
  X(DepthRatio, Even)      /* 5-level two-sided depth / its ewma 600s */                         \
  X(SpreadRatio, Even)     /* spread / its ewma 600s */                                          \
  X(CentroidSkew, Odd)     /* (ca-cb)/(ca+cb), c = qty-weighted distance from mid, 20 levels */  \
  X(Migration5s, Odd)      /* dsum 5s of (d ca - d cb)/(ca+cb) while both touches are unchanged */\
  X(Ret1sBps, Odd)         /* own mid return over the last 1s */                                 \
  X(Ret10sBps, Odd)        /* own mid return over the last 10s */                                \
  X(LeaderRet1sBps, Odd)   /* leader return over the last 1s (trade or mid, whichever is newer) */\
  X(LeaderRet10sBps, Odd)  /* same, 10s */                                                       \
  X(LeaderTfi1s, Odd)      /* leader dsum signed trade notional 1s / its ewma 600s absolute */   \
  X(Disloc60s, Odd)        /* leader-implied fair value minus own mid, bps; basis ewma 60s */    \
  X(Disloc600s, Odd)       /* same with basis ewma 600s */

enum class Parity : std::uint8_t { Even, Odd };
enum class F : std::uint8_t {
#define X(name, parity) name,
  HFT_FEATURES(X)
#undef X
  Count
};
inline constexpr std::size_t kNumFeatures = static_cast<std::size_t>(F::Count);
inline constexpr std::array<std::string_view, kNumFeatures> kFeatureNames = {
#define X(name, parity) #name,
    HFT_FEATURES(X)
#undef X
};
inline constexpr std::array<Parity, kNumFeatures> kFeatureParity = {
#define X(name, parity) Parity::parity,
    HFT_FEATURES(X)
#undef X
};

struct FeatureVector {
  std::array<double, kNumFeatures> v{};
  Nanos exch_ns = 0;
  bool valid = false;  // false until the book is valid and every slow average has warmed up
  double operator[](F f) const { return v[static_cast<std::size_t>(f)]; }
  double& operator[](F f) { return v[static_cast<std::size_t>(f)]; }
};

}  // namespace hft
