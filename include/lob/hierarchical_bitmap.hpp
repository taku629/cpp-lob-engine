#pragma once

#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace lob {

// 3-level 64-bit hierarchical bitmap supporting up to 64^3 = 262,144 price ticks.
// Provides strict O(1) set/clear/min/max/next_higher/next_lower using hardware
// TZCNT/LZCNT instructions (std::countr_zero / std::countl_zero).
// For 65,536 ticks, total memory is ~8.1 KB (fits entirely in L1d cache).
class HierarchicalBitmap {
 public:
  static constexpr std::size_t kMaxTicks = 64ULL * 64ULL * 64ULL;  // 262,144
  static constexpr std::size_t kNone     = static_cast<std::size_t>(-1);

  explicit HierarchicalBitmap(std::size_t num_ticks) : num_ticks_(num_ticks) {
    if (num_ticks == 0 || num_ticks > kMaxTicks) {
      throw std::invalid_argument("HierarchicalBitmap num_ticks must be in [1, 262144]");
    }
    const std::size_t l0_words = (num_ticks + 63) / 64;
    const std::size_t l1_words = (l0_words + 63) / 64;
    l0_.assign(l0_words, 0ULL);
    l1_.assign(l1_words, 0ULL);
    l2_ = 0ULL;
  }

  void clear_all() noexcept {
    std::fill(l0_.begin(), l0_.end(), 0ULL);
    std::fill(l1_.begin(), l1_.end(), 0ULL);
    l2_ = 0ULL;
  }

  [[nodiscard]] bool empty() const noexcept { return l2_ == 0ULL; }

  [[nodiscard]] bool test(std::size_t idx) const noexcept {
    assert(idx < num_ticks_);
    return (l0_[idx >> 6] & (1ULL << (idx & 63))) != 0ULL;
  }

  void set(std::size_t idx) noexcept {
    assert(idx < num_ticks_);
    const std::size_t w0 = idx >> 6;
    const std::size_t w1 = w0 >> 6;
    l0_[w0] |= (1ULL << (idx & 63));
    l1_[w1] |= (1ULL << (w0 & 63));
    l2_ |= (1ULL << w1);
  }

  void clear(std::size_t idx) noexcept {
    assert(idx < num_ticks_);
    const std::size_t w0 = idx >> 6;
    l0_[w0] &= ~(1ULL << (idx & 63));
    if (l0_[w0] == 0ULL) {
      const std::size_t w1 = w0 >> 6;
      l1_[w1] &= ~(1ULL << (w0 & 63));
      if (l1_[w1] == 0ULL) {
        l2_ &= ~(1ULL << w1);
      }
    }
  }

  // Returns lowest set index, or kNone if empty.
  [[nodiscard]] std::size_t find_first() const noexcept {
    if (l2_ == 0ULL) [[unlikely]] {
      return kNone;
    }
    const std::size_t w1 = static_cast<std::size_t>(std::countr_zero(l2_));
    const std::size_t b1 = static_cast<std::size_t>(std::countr_zero(l1_[w1]));
    const std::size_t w0 = (w1 << 6) | b1;
    const std::size_t b0 = static_cast<std::size_t>(std::countr_zero(l0_[w0]));
    return (w0 << 6) | b0;
  }

  // Returns highest set index, or kNone if empty.
  [[nodiscard]] std::size_t find_last() const noexcept {
    if (l2_ == 0ULL) [[unlikely]] {
      return kNone;
    }
    const std::size_t w1 = static_cast<std::size_t>(63 - std::countl_zero(l2_));
    const std::size_t b1 = static_cast<std::size_t>(63 - std::countl_zero(l1_[w1]));
    const std::size_t w0 = (w1 << 6) | b1;
    const std::size_t b0 = static_cast<std::size_t>(63 - std::countl_zero(l0_[w0]));
    return (w0 << 6) | b0;
  }

  // Returns smallest set index strictly greater than idx, or kNone if none.
  [[nodiscard]] std::size_t find_next(std::size_t idx) const noexcept {
    if (idx + 1 >= num_ticks_ || l2_ == 0ULL) {
      return kNone;
    }
    std::size_t next = idx + 1;
    std::size_t w0   = next >> 6;
    std::size_t bit0 = next & 63;

    // 1. Check remaining bits in current L0 word.
    std::uint64_t masked0 = l0_[w0] & (~0ULL << bit0);
    if (masked0 != 0ULL) {
      return (w0 << 6) | static_cast<std::size_t>(std::countr_zero(masked0));
    }

    // 2. Check remaining bits in current L1 word.
    std::size_t w1   = w0 >> 6;
    std::size_t bit1 = (w0 & 63) + 1;
    if (bit1 < 64) {
      std::uint64_t masked1 = l1_[w1] & (~0ULL << bit1);
      if (masked1 != 0ULL) {
        const std::size_t b1 = static_cast<std::size_t>(std::countr_zero(masked1));
        const std::size_t target_w0 = (w1 << 6) | b1;
        return (target_w0 << 6) | static_cast<std::size_t>(std::countr_zero(l0_[target_w0]));
      }
    }

    // 3. Check remaining bits in L2 word.
    std::size_t bit2 = w1 + 1;
    if (bit2 >= 64) {
      return kNone;
    }
    std::uint64_t masked2 = l2_ & (~0ULL << bit2);
    if (masked2 == 0ULL) {
      return kNone;
    }
    const std::size_t target_w1 = static_cast<std::size_t>(std::countr_zero(masked2));
    const std::size_t b1 = static_cast<std::size_t>(std::countr_zero(l1_[target_w1]));
    const std::size_t target_w0 = (target_w1 << 6) | b1;
    return (target_w0 << 6) | static_cast<std::size_t>(std::countr_zero(l0_[target_w0]));
  }

  // Returns largest set index strictly less than idx, or kNone if none.
  [[nodiscard]] std::size_t find_prev(std::size_t idx) const noexcept {
    if (idx == 0 || l2_ == 0ULL) {
      return kNone;
    }
    std::size_t prev = idx - 1;
    std::size_t w0   = prev >> 6;
    std::size_t bit0 = prev & 63;

    // 1. Check bits [0..bit0] in current L0 word.
    const std::uint64_t mask0 = (bit0 == 63) ? ~0ULL : ((1ULL << (bit0 + 1)) - 1ULL);
    std::uint64_t masked0 = l0_[w0] & mask0;
    if (masked0 != 0ULL) {
      return (w0 << 6) | static_cast<std::size_t>(63 - std::countl_zero(masked0));
    }

    // 2. Check lower bits in current L1 word.
    std::size_t w1 = w0 >> 6;
    std::size_t pos1 = w0 & 63;
    if (pos1 > 0) {
      const std::uint64_t mask1 = (1ULL << pos1) - 1ULL;
      std::uint64_t masked1 = l1_[w1] & mask1;
      if (masked1 != 0ULL) {
        const std::size_t b1 = static_cast<std::size_t>(63 - std::countl_zero(masked1));
        const std::size_t target_w0 = (w1 << 6) | b1;
        return (target_w0 << 6) | static_cast<std::size_t>(63 - std::countl_zero(l0_[target_w0]));
      }
    }

    // 3. Check lower bits in L2 word.
    if (w1 == 0) {
      return kNone;
    }
    const std::uint64_t mask2 = (1ULL << w1) - 1ULL;
    std::uint64_t masked2 = l2_ & mask2;
    if (masked2 == 0ULL) {
      return kNone;
    }
    const std::size_t target_w1 = static_cast<std::size_t>(63 - std::countl_zero(masked2));
    const std::size_t b1 = static_cast<std::size_t>(63 - std::countl_zero(l1_[target_w1]));
    const std::size_t target_w0 = (target_w1 << 6) | b1;
    return (target_w0 << 6) | static_cast<std::size_t>(63 - std::countl_zero(l0_[target_w0]));
  }

 private:
  std::size_t                num_ticks_ = 0;
  std::vector<std::uint64_t> l0_;
  std::vector<std::uint64_t> l1_;
  std::uint64_t              l2_ = 0ULL;
};

}  // namespace lob
