#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace lob {

// Lock-free Single-Producer Single-Consumer (SPSC) bounded ring buffer.
// Key HFT engineering details:
//   - Cache-line isolation (alignas(64)) between producer & consumer indices to avoid false sharing.
//   - Cached remote head/tail snapshots to minimize cross-core cache-coherency traffic.
//   - Strict acquire/release memory ordering (no seq_cst fences on hot path).
template <typename T>
  requires std::is_trivially_copyable_v<T>
class SpscQueue {
 public:
  static constexpr std::size_t kCacheLine = 64;

  explicit SpscQueue(std::size_t min_capacity)
      : capacity_(std::bit_ceil(std::max<std::size_t>(2, min_capacity))),
        mask_(capacity_ - 1),
        buffer_(capacity_) {
    if (capacity_ < 2) {
      throw std::invalid_argument("SpscQueue capacity must be >= 2");
    }
  }

  SpscQueue(const SpscQueue&) = delete;
  SpscQueue& operator=(const SpscQueue&) = delete;

  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  // Producer-only: non-blocking push. Returns false if full.
  [[nodiscard]] bool try_push(const T& item) noexcept {
    const std::size_t head = head_.load(std::memory_order_relaxed);
    if (head - cached_tail_ >= capacity_) [[unlikely]] {
      cached_tail_ = tail_.load(std::memory_order_acquire);
      if (head - cached_tail_ >= capacity_) {
        return false;
      }
    }
    buffer_[head & mask_] = item;
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

  // Consumer-only: non-blocking pop. Returns false if empty.
  [[nodiscard]] bool try_pop(T& out) noexcept {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    if (cached_head_ == tail) [[unlikely]] {
      cached_head_ = head_.load(std::memory_order_acquire);
      if (cached_head_ == tail) {
        return false;
      }
    }
    out = buffer_[tail & mask_];
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  // Consumer-only: pop up to max_count items into out_buf with a single release store.
  std::size_t try_pop_batch(T* out_buf, std::size_t max_count) noexcept {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    std::size_t avail = cached_head_ - tail;
    if (avail == 0) {
      cached_head_ = head_.load(std::memory_order_acquire);
      avail = cached_head_ - tail;
      if (avail == 0) return 0;
    }
    const std::size_t n = avail < max_count ? avail : max_count;
    for (std::size_t i = 0; i < n; ++i) {
      out_buf[i] = buffer_[(tail + i) & mask_];
    }
    tail_.store(tail + n, std::memory_order_release);
    return n;
  }

  [[nodiscard]] std::size_t approx_size() const noexcept {
    return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
  }

 private:
  const std::size_t capacity_;
  const std::size_t mask_;
  std::vector<T>    buffer_;

  // Producer-owned cache line.
  alignas(kCacheLine) std::atomic<std::size_t> head_{0};
  std::size_t cached_tail_{0};

  // Consumer-owned cache line.
  alignas(kCacheLine) std::atomic<std::size_t> tail_{0};
  std::size_t cached_head_{0};
};

}  // namespace lob
