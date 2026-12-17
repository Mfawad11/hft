// Bounded single-producer/single-consumer ring with in-place construction. Each side caches the
// other side's index so an uncontended operation touches no shared cache line.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>

namespace hft {

template <class T>
class SpscRing {
 public:
  explicit SpscRing(std::size_t capacity_pow2)
      : mask_(capacity_pow2 - 1), slots_(std::make_unique<T[]>(capacity_pow2)) {  // value-init prefaults pages
    if (capacity_pow2 == 0 || (capacity_pow2 & mask_) != 0) throw std::invalid_argument("ring capacity must be a power of two");
  }

  // Producer. Returns nullptr when full: the caller decides whether that is fatal (market data
  // must treat it as a gap; silently dropping would corrupt the book).
  T* try_claim() {
    const std::uint64_t t = tail_.load(std::memory_order_relaxed);
    if (t - head_cache_ > mask_) {
      head_cache_ = head_.load(std::memory_order_acquire);
      if (t - head_cache_ > mask_) return nullptr;
    }
    return &slots_[t & mask_];
  }
  void publish() { tail_.store(tail_.load(std::memory_order_relaxed) + 1, std::memory_order_release); }

  // Consumer. The pointer stays valid until pop().
  T* front() {
    const std::uint64_t h = head_.load(std::memory_order_relaxed);
    if (h == tail_cache_) {
      tail_cache_ = tail_.load(std::memory_order_acquire);
      if (h == tail_cache_) return nullptr;
    }
    return &slots_[h & mask_];
  }
  void pop() { head_.store(head_.load(std::memory_order_relaxed) + 1, std::memory_order_release); }

  std::size_t size_approx() const {
    return static_cast<std::size_t>(tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire));
  }
  std::size_t capacity() const { return mask_ + 1; }

 private:
  alignas(64) std::atomic<std::uint64_t> tail_{0};
  std::uint64_t head_cache_ = 0;  // producer-owned
  alignas(64) std::atomic<std::uint64_t> head_{0};
  std::uint64_t tail_cache_ = 0;  // consumer-owned
  alignas(64) const std::size_t mask_;
  std::unique_ptr<T[]> slots_;
};

}  // namespace hft
