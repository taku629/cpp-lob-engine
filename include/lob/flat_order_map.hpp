#pragma once

#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include "lob/types.hpp"

namespace lob {

// Fixed-capacity open-addressed hash table (OrderId -> uint32_t pool index).
// Uses SplitMix64 hashing + linear probing with backward-shift deletion so
// millions of insert/erase cycles never accumulate tombstones or allocate memory.
class FlatOrderMap {
 public:
  static constexpr std::uint32_t kNotFound = std::numeric_limits<std::uint32_t>::max();

  explicit FlatOrderMap(std::size_t max_entries) {
    // Target <= 50% load factor for short probe chains (1-2 cache lines).
    std::size_t cap = std::bit_ceil(std::max<std::size_t>(16, max_entries * 2));
    mask_ = cap - 1;
    slots_.assign(cap, Slot{kInvalidOrderId, kNotFound});
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return slots_.size(); }

  void clear() noexcept {
    std::fill(slots_.begin(), slots_.end(), Slot{kInvalidOrderId, kNotFound});
    size_ = 0;
  }

  [[nodiscard]] std::uint32_t find(OrderId key) const noexcept {
    if (key == kInvalidOrderId) [[unlikely]] {
      return kNotFound;
    }
    std::size_t idx = hash_key(key) & mask_;
    while (true) {
      const Slot& s = slots_[idx];
      if (s.key == key) [[likely]] {
        return s.value;
      }
      if (s.key == kInvalidOrderId) {
        return kNotFound;
      }
      idx = (idx + 1) & mask_;
    }
  }

  // Returns false if duplicate key already exists or table is full.
  [[nodiscard]] bool insert(OrderId key, std::uint32_t value) noexcept {
    if (key == kInvalidOrderId || size_ + 1 >= slots_.size()) [[unlikely]] {
      return false;
    }
    std::size_t idx = hash_key(key) & mask_;
    while (true) {
      Slot& s = slots_[idx];
      if (s.key == kInvalidOrderId) [[likely]] {
        s.key = key;
        s.value = value;
        ++size_;
        return true;
      }
      if (s.key == key) {
        return false;
      }
      idx = (idx + 1) & mask_;
    }
  }

  // Erases key and returns its previous value, or kNotFound if absent.
  // Performs backward-shift deletion to avoid tombstones.
  std::uint32_t erase(OrderId key) noexcept {
    if (key == kInvalidOrderId) [[unlikely]] {
      return kNotFound;
    }
    std::size_t idx = hash_key(key) & mask_;
    while (true) {
      const Slot& s = slots_[idx];
      if (s.key == kInvalidOrderId) {
        return kNotFound;
      }
      if (s.key == key) [[likely]] {
        const std::uint32_t old_val = s.value;
        backward_shift_delete(idx);
        --size_;
        return old_val;
      }
      idx = (idx + 1) & mask_;
    }
  }

 private:
  struct Slot {
    OrderId       key;
    std::uint32_t value;
  };

  [[nodiscard]] static std::size_t hash_key(OrderId x) noexcept {
    // SplitMix64 finalizer: strong avalanche for sequential OrderIds.
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return static_cast<std::size_t>(x ^ (x >> 31));
  }

  void backward_shift_delete(std::size_t hole) noexcept {
    std::size_t curr = (hole + 1) & mask_;
    while (slots_[curr].key != kInvalidOrderId) {
      const std::size_t ideal = hash_key(slots_[curr].key) & mask_;
      // Move curr into hole iff hole lies cyclically in [ideal, curr).
      const std::size_t dist_curr = (curr - ideal) & mask_;
      const std::size_t dist_hole = (hole - ideal) & mask_;
      if (dist_hole < dist_curr) {
        slots_[hole] = slots_[curr];
        hole = curr;
      }
      curr = (curr + 1) & mask_;
    }
    slots_[hole].key = kInvalidOrderId;
    slots_[hole].value = kNotFound;
  }

  std::vector<Slot> slots_;
  std::size_t       mask_ = 0;
  std::size_t       size_ = 0;
};

}  // namespace lob
