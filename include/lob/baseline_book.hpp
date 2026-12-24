#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "lob/types.hpp"

namespace lob {

// V0 Reference Engine: Idiomatic STL implementation using
// std::map<Price, Level> + std::list<Order> + std::unordered_map<OrderId, Locator>.
// Supports GTC/IOC/FOK/PostOnly/Market, STP, and Iceberg (hidden reserve with tail replenishment).
class BaselineBook {
 public:
  struct Config {
    Price       min_price  = 0;
    Price       max_price  = 65535;
    std::size_t max_orders = 1'000'000;
  };

  explicit BaselineBook(Config cfg) : cfg_(cfg) {
    if (cfg_.max_price < cfg_.min_price) {
      throw std::invalid_argument("BaselineBook: max_price must be >= min_price");
    }
  }

  BaselineBook() : BaselineBook(Config{}) {}

  void reset() {
    bids_.clear();
    asks_.clear();
    index_.clear();
  }

  template <typename TradeSink = NullTradeSink>
  OrderResult process(const OrderRequest& req, TradeSink&& sink = {}) {
    switch (req.action) {
      case ActionType::Add:
        return add_order(req, std::forward<TradeSink>(sink));
      case ActionType::Cancel:
        return cancel_order(req.order_id);
      case ActionType::Modify:
        return modify_order(req.order_id, req.price, req.qty, req.timestamp,
                            std::forward<TradeSink>(sink), req.stp_mode);
    }
    return OrderResult{req.order_id, 0, 0, RejectReason::InvalidPrice, false, 0, 0};
  }

  template <typename TradeSink = NullTradeSink>
  OrderResult add_order(const OrderRequest& req, TradeSink&& sink = {}) {
    OrderResult res{};
    res.order_id = req.order_id;

    if (req.qty == 0) {
      res.reject = RejectReason::InvalidQuantity;
      return res;
    }
    if (req.order_id == kInvalidOrderId || index_.find(req.order_id) != index_.end()) {
      res.reject = RejectReason::DuplicateOrderId;
      return res;
    }
    if (req.type != OrderType::Market &&
        (req.price < cfg_.min_price || req.price > cfg_.max_price)) {
      res.reject = RejectReason::PriceOutOfRange;
      return res;
    }

    if (req.type == OrderType::PostOnly) {
      if (would_cross(req.side, req.price)) {
        res.reject = RejectReason::PostOnlyWouldCross;
        return res;
      }
      if (index_.size() >= cfg_.max_orders) {
        res.reject = RejectReason::PoolExhausted;
        return res;
      }
      insert_resting(req.order_id, req.side, req.price, req.qty, req.timestamp, req.trader_id,
                     req.peak_qty);
      res.accepted = true;
      res.remaining_qty = req.qty;
      return res;
    }

    if (req.type == OrderType::FOK) {
      if (!can_fill_completely(req)) {
        res.reject = RejectReason::FokInsufficientQty;
        return res;
      }
    }

    Qty remaining = req.qty;
    bool stp_halted = false;
    if (req.side == Side::Buy) {
      match_against(asks_, req, remaining, res, stp_halted, sink);
    } else {
      match_against(bids_, req, remaining, res, stp_halted, sink);
    }

    if (!stp_halted && remaining > 0 && req.type == OrderType::Limit) {
      if (index_.size() >= cfg_.max_orders) {
        res.reject = RejectReason::PoolExhausted;
        res.remaining_qty = remaining;
        res.accepted = (res.filled_qty > 0);
        return res;
      }
      insert_resting(req.order_id, req.side, req.price, remaining, req.timestamp, req.trader_id,
                     req.peak_qty);
      res.remaining_qty = remaining;
    } else {
      res.remaining_qty = 0;
    }

    res.accepted = true;
    return res;
  }

  OrderResult cancel_order(OrderId order_id) {
    OrderResult res{};
    res.order_id = order_id;

    auto it = index_.find(order_id);
    if (it == index_.end()) {
      res.reject = RejectReason::UnknownOrderId;
      return res;
    }

    const Locator loc = it->second;
    const Qty canceled_qty = loc.order_it->qty + loc.order_it->hidden_qty;
    erase_resting(loc);
    index_.erase(it);

    res.accepted = true;
    res.remaining_qty = canceled_qty;
    return res;
  }

  // Partial size reduction by delta (used by ITCH 5.0 Order Executed 'E' and Order Cancel 'X').
  OrderResult reduce_order(OrderId order_id, Qty reduce_qty) {
    OrderResult res{};
    res.order_id = order_id;
    auto it = index_.find(order_id);
    if (it == index_.end()) {
      res.reject = RejectReason::UnknownOrderId;
      return res;
    }
    if (reduce_qty == 0) {
      res.accepted = true;
      res.remaining_qty = it->second.order_it->qty;
      return res;
    }
    Locator& loc = it->second;
    if (reduce_qty >= loc.order_it->qty) {
      erase_resting(loc);
      index_.erase(it);
      res.accepted = true;
      res.remaining_qty = 0;
      return res;
    }
    loc.order_it->qty -= reduce_qty;
    if (loc.side == Side::Buy) {
      bids_.at(loc.price).total_qty -= reduce_qty;
    } else {
      asks_.at(loc.price).total_qty -= reduce_qty;
    }
    res.accepted = true;
    res.remaining_qty = loc.order_it->qty;
    return res;
  }

  template <typename TradeSink = NullTradeSink>
  OrderResult replace_order_id(OrderId orig_id, OrderId new_id, Price new_price, Qty new_qty,
                               Timestamp ts, TradeSink&& sink = {}) {
    OrderResult res{};
    res.order_id = new_id;
    auto it = index_.find(orig_id);
    if (it == index_.end()) {
      res.reject = RejectReason::UnknownOrderId;
      return res;
    }
    const Side side = it->second.side;
    const TraderId tid = it->second.order_it->trader_id;
    erase_resting(it->second);
    index_.erase(it);

    OrderRequest req{};
    req.timestamp = ts;
    req.order_id = new_id;
    req.price = new_price;
    req.qty = new_qty;
    req.action = ActionType::Add;
    req.side = side;
    req.type = OrderType::Limit;
    req.trader_id = tid;
    return add_order(req, std::forward<TradeSink>(sink));
  }

  template <typename TradeSink = NullTradeSink>
  OrderResult modify_order(OrderId order_id, Price new_price, Qty new_qty, Timestamp ts,
                           TradeSink&& sink = {}, StpMode stp_mode = StpMode::None) {
    OrderResult res{};
    res.order_id = order_id;

    auto it = index_.find(order_id);
    if (it == index_.end()) {
      res.reject = RejectReason::UnknownOrderId;
      return res;
    }

    if (new_qty == 0) {
      const Locator loc = it->second;
      erase_resting(loc);
      index_.erase(it);
      res.accepted = true;
      res.remaining_qty = 0;
      return res;
    }

    if (new_price < cfg_.min_price || new_price > cfg_.max_price) {
      res.reject = RejectReason::PriceOutOfRange;
      return res;
    }

    Locator& loc = it->second;
    if (new_price == loc.price && loc.order_it->hidden_qty == 0 && new_qty <= loc.order_it->qty) {
      const Qty delta = loc.order_it->qty - new_qty;
      loc.order_it->qty = new_qty;
      if (loc.side == Side::Buy) {
        bids_.at(loc.price).total_qty -= delta;
      } else {
        asks_.at(loc.price).total_qty -= delta;
      }
      res.accepted = true;
      res.remaining_qty = new_qty;
      return res;
    }

    const Side side = loc.side;
    const TraderId tid = loc.order_it->trader_id;
    const Qty peak = loc.order_it->peak_qty;
    erase_resting(loc);
    index_.erase(it);

    OrderRequest repl{};
    repl.timestamp = ts;
    repl.order_id = order_id;
    repl.price = new_price;
    repl.qty = new_qty;
    repl.action = ActionType::Add;
    repl.side = side;
    repl.type = OrderType::Limit;
    repl.stp_mode = stp_mode;
    repl.trader_id = tid;
    repl.peak_qty = peak;
    return add_order(repl, std::forward<TradeSink>(sink));
  }

  [[nodiscard]] TopOfBook top_of_book() const noexcept {
    TopOfBook tob{};
    if (!bids_.empty()) {
      tob.best_bid = bids_.begin()->first;
      tob.best_bid_qty = bids_.begin()->second.total_qty;
    }
    if (!asks_.empty()) {
      tob.best_ask = asks_.begin()->first;
      tob.best_ask_qty = asks_.begin()->second.total_qty;
    }
    return tob;
  }

  std::size_t top_levels_into(Side side, PriceLevelSnapshot* out,
                              std::size_t max_levels) const noexcept {
    std::size_t n = 0;
    if (side == Side::Buy) {
      for (const auto& [px, lvl] : bids_) {
        if (n >= max_levels) break;
        out[n++] = {px, lvl.total_qty, static_cast<std::uint32_t>(lvl.orders.size())};
      }
    } else {
      for (const auto& [px, lvl] : asks_) {
        if (n >= max_levels) break;
        out[n++] = {px, lvl.total_qty, static_cast<std::uint32_t>(lvl.orders.size())};
      }
    }
    return n;
  }

  [[nodiscard]] std::vector<PriceLevelSnapshot> depth(Side side, std::size_t levels) const {
    std::vector<PriceLevelSnapshot> out(levels);
    const std::size_t n = top_levels_into(side, out.data(), levels);
    out.resize(n);
    return out;
  }

  [[nodiscard]] std::size_t active_order_count() const noexcept { return index_.size(); }
  [[nodiscard]] std::size_t bid_level_count() const noexcept { return bids_.size(); }
  [[nodiscard]] std::size_t ask_level_count() const noexcept { return asks_.size(); }

  [[nodiscard]] std::uint64_t book_checksum() const noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const auto& [px, lvl] : bids_) {
      for (const auto& o : lvl.orders) {
        h = fnv1a_mix(h, static_cast<std::uint64_t>(px));
        h = fnv1a_mix(h, o.id);
        h = fnv1a_mix(h, o.qty);
        if (o.hidden_qty > 0) h = fnv1a_mix(h, o.hidden_qty);
      }
    }
    h = fnv1a_mix(h, 0xFFFFFFFFFFFFFFFFULL);
    for (const auto& [px, lvl] : asks_) {
      for (const auto& o : lvl.orders) {
        h = fnv1a_mix(h, static_cast<std::uint64_t>(px));
        h = fnv1a_mix(h, o.id);
        h = fnv1a_mix(h, o.qty);
        if (o.hidden_qty > 0) h = fnv1a_mix(h, o.hidden_qty);
      }
    }
    return h;
  }

 private:
  struct Order {
    OrderId   id;
    Qty       qty;         // Displayed visible quantity
    Qty       hidden_qty;  // Iceberg reserve quantity
    Qty       peak_qty;    // Iceberg clip size (0 = non-iceberg)
    Timestamp timestamp;
    TraderId  trader_id;
  };

  struct Level {
    Qty              total_qty = 0;  // Displayed visible total quantity
    Qty              hidden_qty = 0; // Total hidden reserve at this level (for fast FOK check)
    std::list<Order> orders;
  };

  using BidMap = std::map<Price, Level, std::greater<Price>>;
  using AskMap = std::map<Price, Level, std::less<Price>>;

  struct Locator {
    Side                       side;
    Price                      price;
    std::list<Order>::iterator order_it;
  };

  [[nodiscard]] bool would_cross(Side side, Price price) const noexcept {
    if (side == Side::Buy) {
      return !asks_.empty() && price >= asks_.begin()->first;
    }
    return !bids_.empty() && price <= bids_.begin()->first;
  }

  [[nodiscard]] bool can_fill_completely(const OrderRequest& req) const noexcept {
    const bool stp_active = (req.stp_mode != StpMode::None && req.trader_id != kNoTraderId);
    Qty avail = 0;
    auto scan = [&](const auto& opp) -> bool {
      for (const auto& [px, lvl] : opp) {
        if (req.side == Side::Buy && px > req.price) break;
        if (req.side == Side::Sell && px < req.price) break;
        if (!stp_active) {
          avail += lvl.total_qty + lvl.hidden_qty;
          if (avail >= req.qty) return true;
        } else {
          for (const auto& o : lvl.orders) {
            if (o.trader_id == req.trader_id) {
              if (req.stp_mode == StpMode::CancelNewest || req.stp_mode == StpMode::CancelBoth) {
                return false;
              }
              continue;
            }
            avail += o.qty + o.hidden_qty;
            if (avail >= req.qty) return true;
          }
        }
      }
      return false;
    };
    return req.side == Side::Buy ? scan(asks_) : scan(bids_);
  }

  template <typename BookMap, typename TradeSink>
  void match_against(BookMap& opp, const OrderRequest& req, Qty& remaining, OrderResult& res,
                     bool& stp_halted, TradeSink& sink) {
    const bool stp_active = (req.stp_mode != StpMode::None && req.trader_id != kNoTraderId);
    while (remaining > 0 && !stp_halted && !opp.empty()) {
      auto lvl_it = opp.begin();
      const Price maker_px = lvl_it->first;
      if (req.type != OrderType::Market) {
        if (req.side == Side::Buy && maker_px > req.price) break;
        if (req.side == Side::Sell && maker_px < req.price) break;
      }

      Level& lvl = lvl_it->second;
      while (remaining > 0 && !stp_halted && !lvl.orders.empty()) {
        Order& maker = lvl.orders.front();
        if (stp_active && maker.trader_id == req.trader_id) {
          if (req.stp_mode == StpMode::CancelNewest) {
            remaining = 0;
            stp_halted = true;
            ++res.stp_cancels;
            res.reject = RejectReason::SelfTradePrevented;
            break;
          }
          if (req.stp_mode == StpMode::CancelOldest) {
            lvl.total_qty -= maker.qty;
            lvl.hidden_qty -= maker.hidden_qty;
            index_.erase(maker.id);
            lvl.orders.pop_front();
            ++res.stp_cancels;
            continue;
          }
          lvl.total_qty -= maker.qty;
          lvl.hidden_qty -= maker.hidden_qty;
          index_.erase(maker.id);
          lvl.orders.pop_front();
          remaining = 0;
          stp_halted = true;
          res.stp_cancels += 2;
          res.reject = RejectReason::SelfTradePrevented;
          break;
        }

        const Qty fill = std::min(remaining, maker.qty);
        remaining -= fill;
        maker.qty -= fill;
        lvl.total_qty -= fill;
        res.filled_qty += fill;
        ++res.trade_count;

        sink(Trade{req.timestamp, maker.id, req.order_id, maker_px, fill, req.side});

        if (maker.qty == 0) {
          if (maker.hidden_qty > 0) {
            // Iceberg replenishment: reveal next clip and move to back of FIFO queue.
            const Qty clip = std::min(maker.peak_qty, maker.hidden_qty);
            maker.qty = clip;
            maker.hidden_qty -= clip;
            lvl.total_qty += clip;
            lvl.hidden_qty -= clip;
            if (lvl.orders.size() > 1) {
              lvl.orders.splice(lvl.orders.end(), lvl.orders, lvl.orders.begin());
            }
          } else {
            index_.erase(maker.id);
            lvl.orders.pop_front();
          }
        }
      }

      if (lvl.orders.empty()) {
        opp.erase(lvl_it);
      }
    }
  }

  void insert_resting(OrderId id, Side side, Price price, Qty total_qty, Timestamp ts,
                      TraderId tid, Qty peak_qty) {
    Qty vis = total_qty;
    Qty hid = 0;
    Qty pk = 0;
    if (peak_qty > 0 && peak_qty < total_qty) {
      vis = peak_qty;
      hid = total_qty - peak_qty;
      pk = peak_qty;
    }
    if (side == Side::Buy) {
      Level& lvl = bids_[price];
      lvl.orders.push_back(Order{id, vis, hid, pk, ts, tid});
      lvl.total_qty += vis;
      lvl.hidden_qty += hid;
      index_.emplace(id, Locator{side, price, std::prev(lvl.orders.end())});
    } else {
      Level& lvl = asks_[price];
      lvl.orders.push_back(Order{id, vis, hid, pk, ts, tid});
      lvl.total_qty += vis;
      lvl.hidden_qty += hid;
      index_.emplace(id, Locator{side, price, std::prev(lvl.orders.end())});
    }
  }

  void erase_resting(const Locator& loc) {
    if (loc.side == Side::Buy) {
      auto lvl_it = bids_.find(loc.price);
      lvl_it->second.total_qty -= loc.order_it->qty;
      lvl_it->second.hidden_qty -= loc.order_it->hidden_qty;
      lvl_it->second.orders.erase(loc.order_it);
      if (lvl_it->second.orders.empty()) {
        bids_.erase(lvl_it);
      }
    } else {
      auto lvl_it = asks_.find(loc.price);
      lvl_it->second.total_qty -= loc.order_it->qty;
      lvl_it->second.hidden_qty -= loc.order_it->hidden_qty;
      lvl_it->second.orders.erase(loc.order_it);
      if (lvl_it->second.orders.empty()) {
        asks_.erase(lvl_it);
      }
    }
  }

  Config                               cfg_;
  BidMap                               bids_;
  AskMap                               asks_;
  std::unordered_map<OrderId, Locator> index_;
};

}  // namespace lob
