// Offset between the venue's clock and ours, from request/response timestamps.
//
// offset = venue_time - local_time. For one exchange with local send time t0, round trip r and venue
// stamp s, the estimate s - (t0 + r/2) is wrong by at most r/2, whatever the asymmetry of the two
// legs. The sample with the smallest round trip therefore has the tightest guarantee and is the only
// one kept.
#pragma once
#include <limits>

#include "hft/core/types.hpp"

namespace hft::net {

class ClockOffset {
 public:
  void add(Nanos local_send, Nanos round_trip, Nanos venue_time) {
    if (round_trip < 0) return;
    ++samples_;
    if (round_trip < rtt_) {
      rtt_ = round_trip;
      offset_ = venue_time - (local_send + round_trip / 2);
    }
  }
  bool valid() const { return samples_ > 0; }
  int samples() const { return samples_; }
  Nanos offset_ns() const { return valid() ? offset_ : 0; }  // add to local time to get venue time
  Nanos min_rtt_ns() const { return valid() ? rtt_ : 0; }
  Nanos error_bound_ns() const { return min_rtt_ns() / 2; }

 private:
  int samples_ = 0;
  Nanos rtt_ = std::numeric_limits<Nanos>::max();
  Nanos offset_ = 0;
};

}  // namespace hft::net
