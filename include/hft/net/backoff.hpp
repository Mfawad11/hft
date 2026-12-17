// Reconnect delay: exponential growth with jitter, so that many clients (or many sockets of one
// client) do not reconnect in lockstep after a venue restart.
#pragma once
#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <random>
#include <stop_token>

namespace hft::net {

class Backoff {
 public:
  Backoff(int min_ms, int max_ms, std::uint64_t seed) : min_(std::max(1, min_ms)), max_(std::max(min_, max_ms)), cur_(min_), rng_(seed) {}
  // Uniform in [c/2, c] where c doubles from min to max on every call.
  int next_ms() {
    const int c = cur_;
    cur_ = cur_ > max_ / 2 ? max_ : cur_ * 2;
    return std::uniform_int_distribution<int>(std::max(1, c / 2), c)(rng_);
  }
  void reset() { cur_ = min_; }

 private:
  int min_, max_, cur_;
  std::mt19937_64 rng_;
};

// Sleeps unless stop is requested. Returns false when stopping.
inline bool sleep_unless_stopped(const std::stop_token& st, int ms) {
  std::mutex mu;
  std::condition_variable_any cv;
  std::unique_lock lock(mu);
  cv.wait_for(lock, st, std::chrono::milliseconds(ms), [] { return false; });
  return !st.stop_requested();
}

}  // namespace hft::net
