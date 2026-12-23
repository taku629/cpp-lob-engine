#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "lob/types.hpp"

namespace lob {

// Zero-allocation inline microstructure snapshot computed directly from an order book.
struct MicrostructureSnapshot {
  double mid_price   = 0.0;
  double spread      = 0.0;
  double micro_price = 0.0;  // Stoikov L1 volume-weighted micro-price
  double l1_obi      = 0.0;  // Level-1 Order Book Imbalance in [-1, 1]
  double l5_obi      = 0.0;  // Inverse-rank weighted Top-5 OBI in [-1, 1]
  bool   valid       = false;
};

// Computes L1 & L5 microstructure signals without heap allocations via book.top_n_into().
template <typename Book>
[[nodiscard]] inline MicrostructureSnapshot compute_microstructure(const Book& book) noexcept {
  MicrostructureSnapshot snap{};
  const TopOfBook tob = book.top_of_book();
  if (!tob.is_two_sided()) {
    return snap;
  }

  const double bid = static_cast<double>(tob.best_bid);
  const double ask = static_cast<double>(tob.best_ask);
  const double bq  = static_cast<double>(tob.best_bid_qty);
  const double aq  = static_cast<double>(tob.best_ask_qty);
  const double l1_sum = bq + aq;

  snap.mid_price = 0.5 * (bid + ask);
  snap.spread = ask - bid;
  if (l1_sum > 0.0) {
    snap.l1_obi = (bq - aq) / l1_sum;
    snap.micro_price = (bid * aq + ask * bq) / l1_sum;
  } else {
    snap.micro_price = snap.mid_price;
  }

  std::array<PriceLevelSnapshot, 5> bids{};
  std::array<PriceLevelSnapshot, 5> asks{};
  const std::size_t nb = book.top_levels_into(Side::Buy, bids.data(), bids.size());
  const std::size_t na = book.top_levels_into(Side::Sell, asks.data(), asks.size());

  double wb = 0.0;
  double wa = 0.0;
  for (std::size_t i = 0; i < nb; ++i) {
    wb += static_cast<double>(bids[i].total_qty) / static_cast<double>(i + 1);
  }
  for (std::size_t i = 0; i < na; ++i) {
    wa += static_cast<double>(asks[i].total_qty) / static_cast<double>(i + 1);
  }
  const double l5_sum = wb + wa;
  snap.l5_obi = (l5_sum > 0.0) ? ((wb - wa) / l5_sum) : 0.0;
  snap.valid = true;
  return snap;
}

// Fixed-capacity circular Trade Flow Imbalance (TFI) tracker (zero allocations).
template <std::size_t Window = 64>
class RollingTfiSink {
 public:
  void reset() noexcept {
    buy_vol_ = 0;
    sell_vol_ = 0;
    count_ = 0;
    head_ = 0;
    total_trades_ = 0;
  }

  void operator()(const Trade& t) noexcept {
    if (count_ == Window) {
      const Entry& old = ring_[head_];
      if (old.side == Side::Buy) {
        buy_vol_ -= old.qty;
      } else {
        sell_vol_ -= old.qty;
      }
    } else {
      ++count_;
    }

    ring_[head_] = Entry{t.qty, t.aggressor_side};
    head_ = (head_ + 1) % Window;
    if (t.aggressor_side == Side::Buy) {
      buy_vol_ += t.qty;
    } else {
      sell_vol_ += t.qty;
    }
    ++total_trades_;
  }

  [[nodiscard]] double tfi() const noexcept {
    const double tot = static_cast<double>(buy_vol_ + sell_vol_);
    if (tot <= 0.0) return 0.0;
    return static_cast<double>(static_cast<std::int64_t>(buy_vol_) -
                               static_cast<std::int64_t>(sell_vol_)) /
           tot;
  }

  [[nodiscard]] std::uint64_t total_trades() const noexcept { return total_trades_; }
  [[nodiscard]] Qty window_buy_vol() const noexcept { return buy_vol_; }
  [[nodiscard]] Qty window_sell_vol() const noexcept { return sell_vol_; }

 private:
  struct Entry {
    Qty  qty  = 0;
    Side side = Side::Buy;
  };

  std::array<Entry, Window> ring_{};
  Qty           buy_vol_      = 0;
  Qty           sell_vol_     = 0;
  std::size_t   count_        = 0;
  std::size_t   head_         = 0;
  std::uint64_t total_trades_ = 0;
};

}  // namespace lob
