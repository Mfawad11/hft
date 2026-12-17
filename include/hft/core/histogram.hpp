// Log-linear latency histogram: 64 linear sub-buckets per power of two, so the relative error of any
// reported percentile is below 1/64 (1.6%). Recording is a few instructions and never allocates.
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>

namespace hft {

class LatencyHistogram {
 public:
  void record(std::uint64_t ns) {
    ++count_;
    sum_ += static_cast<double>(ns);
    max_ = std::max(max_, ns);
    min_ = std::min(min_, ns);
    ++buckets_[index(ns)];
  }
  // Smallest bucket upper bound v such that at least q*count samples are <= v. q in (0, 1].
  std::uint64_t percentile(double q) const {
    if (count_ == 0) return 0;
    const double exact = q * static_cast<double>(count_);
    auto target = static_cast<std::uint64_t>(exact);
    if (static_cast<double>(target) < exact) ++target;
    target = std::max<std::uint64_t>(target, 1);
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i < kBuckets; ++i) {
      seen += buckets_[i];
      if (seen >= target) return std::min(upper(i), max_);
    }
    return max_;
  }
  void merge(const LatencyHistogram& o) {
    for (std::size_t i = 0; i < kBuckets; ++i) buckets_[i] += o.buckets_[i];
    count_ += o.count_;
    sum_ += o.sum_;
    max_ = std::max(max_, o.max_);
    min_ = std::min(min_, o.min_);
  }
  void reset() { *this = LatencyHistogram{}; }
  std::uint64_t count() const { return count_; }
  std::uint64_t max() const { return max_; }
  std::uint64_t min() const { return count_ ? min_ : 0; }
  double mean() const { return count_ ? sum_ / static_cast<double>(count_) : 0; }

 private:
  static constexpr int kSub = 6;
  static constexpr int kMaxExp = 40;  // clamps at about 18 minutes
  static constexpr std::size_t kBuckets = static_cast<std::size_t>(kMaxExp - kSub + 2) << kSub;

  static std::size_t index(std::uint64_t v) {
    v = std::min<std::uint64_t>(v, (std::uint64_t{1} << kMaxExp) - 1);
    if (v < (1u << kSub)) return static_cast<std::size_t>(v);
    const int shift = static_cast<int>(std::bit_width(v)) - 1 - kSub;
    return (static_cast<std::size_t>(shift + 1) << kSub) + static_cast<std::size_t>((v >> shift) - (1u << kSub));
  }
  static std::uint64_t upper(std::size_t i) {
    if (i < (1u << kSub)) return i;
    const int shift = static_cast<int>(i >> kSub) - 1;
    const std::uint64_t base = (std::uint64_t{1} << kSub) + (i & ((1u << kSub) - 1));
    return ((base + 1) << shift) - 1;
  }
  std::array<std::uint64_t, kBuckets> buckets_{};
  std::uint64_t count_ = 0, max_ = 0, min_ = ~std::uint64_t{0};
  double sum_ = 0;
};

}  // namespace hft
