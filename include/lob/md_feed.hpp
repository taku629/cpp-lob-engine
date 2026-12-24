#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "lob/types.hpp"

namespace lob {

enum class L2DeltaType : std::uint8_t {
  SetLevel    = 0,  // Update (or create) visible total quantity & order count at price
  DeleteLevel = 1,  // Price level became empty
};

// Compact 32-byte incremental L2 market data update message.
struct L2Delta {
  SeqNum        seq_num     = 0;
  Timestamp     timestamp   = 0;
  Price         price       = 0;
  Qty           total_qty   = 0;
  std::uint32_t order_count = 0;
  Side          side        = Side::Buy;
  L2DeltaType   type        = L2DeltaType::SetLevel;
};

// Reconstructs the exact L2 book purely from incremental L2Delta messages.
// Used to verify 100% feed-to-book parity against PoolBook/BaselineBook depth snapshots.
class ShadowL2Book {
 public:
  void reset() {
    bids_.clear();
    asks_.clear();
    last_seq_ = 0;
    delta_count_ = 0;
  }

  void apply(const L2Delta& d) {
    last_seq_ = d.seq_num;
    ++delta_count_;
    if (d.side == Side::Buy) {
      if (d.type == L2DeltaType::DeleteLevel || d.total_qty == 0) {
        bids_.erase(d.price);
      } else {
        bids_[d.price] = {d.price, d.total_qty, d.order_count};
      }
    } else {
      if (d.type == L2DeltaType::DeleteLevel || d.total_qty == 0) {
        asks_.erase(d.price);
      } else {
        asks_[d.price] = {d.price, d.total_qty, d.order_count};
      }
    }
  }

  [[nodiscard]] std::vector<PriceLevelSnapshot> depth(Side side, std::size_t levels) const {
    std::vector<PriceLevelSnapshot> out;
    out.reserve(levels);
    if (side == Side::Buy) {
      for (const auto& [px, snap] : bids_) {
        if (out.size() >= levels) break;
        out.push_back(snap);
      }
    } else {
      for (const auto& [px, snap] : asks_) {
        if (out.size() >= levels) break;
        out.push_back(snap);
      }
    }
    return out;
  }

  [[nodiscard]] std::size_t bid_level_count() const noexcept { return bids_.size(); }
  [[nodiscard]] std::size_t ask_level_count() const noexcept { return asks_.size(); }
  [[nodiscard]] std::uint64_t delta_count() const noexcept { return delta_count_; }

 private:
  std::map<Price, PriceLevelSnapshot, std::greater<Price>> bids_;
  std::map<Price, PriceLevelSnapshot, std::less<Price>>    asks_;
  SeqNum        last_seq_    = 0;
  std::uint64_t delta_count_ = 0;
};

// Zero-allocation L2 incremental diff publisher wrapping any OrderBook engine.
// Compares top-K levels (or full touched levels via direct snapshot diff) and emits
// minimal L2Delta updates to a caller-supplied DeltaSink without heap allocations.
template <typename Book, std::size_t MaxLevels = 64>
class L2FeedPublisher {
 public:
  explicit L2FeedPublisher(Book& book) : book_(book) {}

  void reset_state() noexcept {
    prev_bid_n_ = 0;
    prev_ask_n_ = 0;
    seq_ = 0;
  }

  template <typename TradeSink, typename DeltaSink>
  OrderResult process_and_publish(const OrderRequest& req, TradeSink&& trade_sink,
                                  DeltaSink&& delta_sink) noexcept {
    const OrderResult res = book_.process(req, std::forward<TradeSink>(trade_sink));
    publish_side(Side::Buy, req.timestamp, prev_bids_, prev_bid_n_, delta_sink);
    publish_side(Side::Sell, req.timestamp, prev_asks_, prev_ask_n_, delta_sink);
    return res;
  }

  [[nodiscard]] SeqNum sequence() const noexcept { return seq_; }

 private:
  template <typename DeltaSink>
  void publish_side(Side side, Timestamp ts, PriceLevelSnapshot* prev, std::size_t& prev_n,
                    DeltaSink& delta_sink) noexcept {
    PriceLevelSnapshot curr[MaxLevels];
    const std::size_t curr_n = book_.top_levels_into(side, curr, MaxLevels);

    // Two-pointer merge over sorted price levels (descending for Buy, ascending for Sell).
    auto comes_before = [side](Price a, Price b) noexcept {
      return (side == Side::Buy) ? (a > b) : (a < b);
    };

    std::size_t i = 0;
    std::size_t j = 0;
    while (i < prev_n && j < curr_n) {
      if (prev[i].price == curr[j].price) {
        if (prev[i].total_qty != curr[j].total_qty || prev[i].order_count != curr[j].order_count) {
          delta_sink(L2Delta{++seq_, ts, curr[j].price, curr[j].total_qty, curr[j].order_count,
                             side, L2DeltaType::SetLevel});
        }
        ++i;
        ++j;
      } else if (comes_before(prev[i].price, curr[j].price)) {
        delta_sink(L2Delta{++seq_, ts, prev[i].price, 0, 0, side, L2DeltaType::DeleteLevel});
        ++i;
      } else {
        delta_sink(L2Delta{++seq_, ts, curr[j].price, curr[j].total_qty, curr[j].order_count,
                           side, L2DeltaType::SetLevel});
        ++j;
      }
    }
    while (i < prev_n) {
      delta_sink(L2Delta{++seq_, ts, prev[i].price, 0, 0, side, L2DeltaType::DeleteLevel});
      ++i;
    }
    while (j < curr_n) {
      delta_sink(L2Delta{++seq_, ts, curr[j].price, curr[j].total_qty, curr[j].order_count,
                         side, L2DeltaType::SetLevel});
      ++j;
    }

    for (std::size_t k = 0; k < curr_n; ++k) {
      prev[k] = curr[k];
    }
    prev_n = curr_n;
  }

  Book&              book_;
  PriceLevelSnapshot prev_bids_[MaxLevels]{};
  PriceLevelSnapshot prev_asks_[MaxLevels]{};
  std::size_t        prev_bid_n_ = 0;
  std::size_t        prev_ask_n_ = 0;
  SeqNum             seq_        = 0;
};

}  // namespace lob
