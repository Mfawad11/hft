// Time sources. Trading logic never reads a clock: `now` is always passed in, which is what makes
// replay deterministic. These functions are for drivers (live loop, benchmarks) only.
#pragma once
#include <time.h>
#include <x86intrin.h>

#include "hft/core/types.hpp"

namespace hft {

inline Nanos read_clock(clockid_t id) {
  timespec ts;
  ::clock_gettime(id, &ts);
  return static_cast<Nanos>(ts.tv_sec) * kSecond + ts.tv_nsec;
}
inline Nanos wall_now() { return read_clock(CLOCK_REALTIME); }
inline Nanos mono_now() { return read_clock(CLOCK_MONOTONIC); }

inline std::uint64_t tsc_now() { return __rdtsc(); }
// Waits for earlier instructions to retire; use around benchmarked regions.
inline std::uint64_t tsc_fenced() {
  unsigned aux;
  const std::uint64_t t = __rdtscp(&aux);
  _mm_lfence();
  return t;
}

// Calibrates the invariant TSC against CLOCK_MONOTONIC_RAW once per process (about 20 ms).
class TscScale {
 public:
  static double ns_per_tick() {
    static const double v = calibrate();
    return v;
  }
  static double to_ns(std::uint64_t ticks) { return static_cast<double>(ticks) * ns_per_tick(); }

 private:
  static double calibrate() {
    const Nanos t0 = read_clock(CLOCK_MONOTONIC_RAW);
    const std::uint64_t c0 = tsc_fenced();
    Nanos t1;
    do { t1 = read_clock(CLOCK_MONOTONIC_RAW); } while (t1 - t0 < 20 * kMilli);
    const std::uint64_t c1 = tsc_fenced();
    return static_cast<double>(t1 - t0) / static_cast<double>(c1 - c0);
  }
};

}  // namespace hft
