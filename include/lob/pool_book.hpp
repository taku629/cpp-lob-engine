#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

#include "lob/flat_order_map.hpp"
#include "lob/hierarchical_bitmap.hpp"
#include "lob/types.hpp"

namespace lob {

// V1 Optimized Engine: Zero-allocation hot-path L3 order book.
// Architecture:
//   1. Pre-allocated fixed-capacity slab (OrderNode pool) with O(1) LIFO free list.
//   2. Intrusive doubly-linked FIFO queues using 32-bit indices (cache-dense).
//   3. Direct-indexed flat price-level array for [min_price, max_price].
//   4. 3-level 64-bit HierarchicalBitmap (hardware TZCNT/LZCNT) for O(1) BBO & sweep.
//   5. Open-addressed FlatOrderMap with backward-shift deletion (no tombstones).
//   6. Full Self-Trade Prevention (STP) & zero-alloc ITCH 5.0 reduce/replace support.
class PoolBook {
 public:
  static constexpr std::uint32_t kNullIdx = std::numeric_limits<std::uint32_t>::max();

  struct Config {
    Price       min_price  = 0;
    Price       max_price  = 65535;
    std::size_t max_orders = 1'000'000;
  };

  explicit PoolBook(Config cfg)
      : cfg_(cfg),
        num_ticks_(validate_tick_count(cfg)),
        bid_levels_(num_ticks_),
        ask_levels_(num_ticks_),
        bid_bitmap_(num_ticks_),
        ask_bitmap_(num_ticks_),
        pool_(cfg.max_orders),
        index_(cfg.max_orders) {
    init_free_list();
  }

  PoolBook() : PoolBook(Config{}) {}

  void reset() noexcept {
    std::fill(bid_levels_.begin(), bid_levels_.end(), PriceLevel{});
    std::fill(ask_levels_.begin(), ask_levels_.end(), PriceLevel{});
    bid_bitmap_.clear_all();
    ask_bitmap_.clear_all();
    index_.clear();
    bid_level_count_ = 0;
    ask_level_count_ = 0;
    best_bid_tick_ = kNoTick;
    best_ask_tick_ = kNoTick;
    init_free_list();
  }

  template <typename TradeSink = NullTradeSink>
  OrderResult process(const OrderRequest& req, TradeSink&& sink = {}) noexcept {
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
  OrderResult add_order(const OrderRequest& req, TradeSink&& sink = {}) noexcept {
    OrderResult res{};
    res.order_id = req.order_id;

    if (req.qty == 0) [[unlikely]] {
      res.reject = RejectReason::InvalidQuantity;
      return res;
    }
    if (req.order_id == kInvalidOrderId) [[unlikely]] {
      res.reject = RejectReason::DuplicateOrderId;
      return res;
    }

    std::size_t tick = 0;
    if (req.type != OrderType::Market) {
      if (req.price < cfg_.min_price || req.price > cfg_.max_price) [[unlikely]] {
        res.reject = RejectReason::PriceOutOfRange;
        return res;
      }
      tick = static_cast<std::size_t>(req.price - cfg_.min_price);
    }

    // Fast path: non-crossing Limit or PostOnly order -> single hash probe!
    if (req.type == OrderType::PostOnly) {
      if (would_cross(req.side, tick)) {
        if (index_.find(req.order_id) != FlatOrderMap::kNotFound) [[unlikely]] {
          res.reject = RejectReason::DuplicateOrderId;
          return res;
        }
        res.reject = RejectReason::PostOnlyWouldCross;
        return res;
      }
      return insert_resting_single_probe(req.order_id, req.side, tick, req.qty, req.timestamp,
                                         req.trader_id);
    }

    if (req.type == OrderType::Limit && !would_cross(req.side, tick)) [[likely]] {
      return insert_resting_single_probe(req.order_id, req.side, tick, req.qty, req.timestamp,
                                         req.trader_id);
    }

    // Aggressive / IOC / FOK / Market path: check duplicate before mutating book.
    if (index_.find(req.order_id) != FlatOrderMap::kNotFound) [[unlikely]] {
      res.reject = RejectReason::DuplicateOrderId;
      return res;
    }

    if (req.type == OrderType::FOK) {
      if (!can_fill_completely(req, tick)) {
        res.reject = RejectReason::FokInsufficientQty;
        return res;
      }
    }

    Qty remaining = req.qty;
    bool stp_halted = false;
    if (req.side == Side::Buy) {
      match_buy(req, tick, remaining, res, stp_halted, sink);
    } else {
      match_sell(req, tick, remaining, res, stp_halted, sink);
    }

    if (!stp_halted && remaining > 0 && req.type == OrderType::Limit) {
      if (free_head_ == kNullIdx) [[unlikely]] {
        res.reject = RejectReason::PoolExhausted;
        res.remaining_qty = remaining;
        res.accepted = (res.filled_qty > 0);
        return res;
      }
      insert_resting(req.order_id, req.side, tick, remaining, req.timestamp, req.trader_id);
      res.remaining_qty = remaining;
    } else {
      res.remaining_qty = 0;
    }

    res.accepted = true;
    return res;
  }

  OrderResult cancel_order(OrderId order_id) noexcept {
    OrderResult res{};
    res.order_id = order_id;

    const std::uint32_t idx = index_.erase(order_id);
    if (idx == FlatOrderMap::kNotFound) [[unlikely]] {
      res.reject = RejectReason::UnknownOrderId;
      return res;
    }

    const OrderNode& node = pool_[idx];
    const Qty canceled_qty = node.qty;
    unlink_node(idx);
    free_node(idx);

    res.accepted = true;
    res.remaining_qty = canceled_qty;
    return res;
  }

  // Partial size reduction by delta (used by ITCH 5.0 Order Executed 'E' and Order Cancel 'X').
  OrderResult reduce_order(OrderId order_id, Qty reduce_qty) noexcept {
    OrderResult res{};
    res.order_id = order_id;

    const std::uint32_t idx = index_.find(order_id);
    if (idx == FlatOrderMap::kNotFound) [[unlikely]] {
      res.reject = RejectReason::UnknownOrderId;
      return res;
    }
    OrderNode& node = pool_[idx];
    if (reduce_qty == 0) {
      res.accepted = true;
      res.remaining_qty = node.qty;
      return res;
    }
    if (reduce_qty >= node.qty) {
      (void)index_.erase(order_id);
      unlink_node(idx);
      free_node(idx);
      res.accepted = true;
      res.remaining_qty = 0;
      return res;
    }
    node.qty -= reduce_qty;
    PriceLevel& lvl = (node.side == Side::Buy) ? bid_levels_[node.tick] : ask_levels_[node.tick];
    lvl.total_qty -= reduce_qty;
    res.accepted = true;
    res.remaining_qty = node.qty;
    return res;
  }

  // ITCH 5.0 Order Replace 'U': atomically replaces orig_id with new_id at (new_price, new_qty).
  template <typename TradeSink = NullTradeSink>
  OrderResult replace_order_id(OrderId orig_id, OrderId new_id, Price new_price, Qty new_qty,
                               Timestamp ts, TradeSink&& sink = {}) noexcept {
    OrderResult res{};
    res.order_id = new_id;
    const std::uint32_t idx = index_.erase(orig_id);
    if (idx == FlatOrderMap::kNotFound) [[unlikely]] {
      res.reject = RejectReason::UnknownOrderId;
      return res;
    }
    const Side side = pool_[idx].side;
    const TraderId tid = pool_[idx].trader_id;
    unlink_node(idx);
    free_node(idx);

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
                           TradeSink&& sink = {}, StpMode stp_mode = StpMode::None) noexcept {
    OrderResult res{};
    res.order_id = order_id;

    const std::uint32_t idx = index_.find(order_id);
    if (idx == FlatOrderMap::kNotFound) [[unlikely]] {
      res.reject = RejectReason::UnknownOrderId;
      return res;
    }

    if (new_qty == 0) {
      (void)index_.erase(order_id);
      unlink_node(idx);
      free_node(idx);
      res.accepted = true;
      res.remaining_qty = 0;
      return res;
    }

    if (new_price < cfg_.min_price || new_price > cfg_.max_price) [[unlikely]] {
      res.reject = RejectReason::PriceOutOfRange;
      return res;
    }

    OrderNode& node = pool_[idx];
    const std::size_t new_tick = static_cast<std::size_t>(new_price - cfg_.min_price);

    if (new_tick == node.tick && new_qty <= node.qty) {
      const Qty delta = node.qty - new_qty;
      node.qty = new_qty;
      PriceLevel& lvl = (node.side == Side::Buy) ? bid_levels_[node.tick] : ask_levels_[node.tick];
      lvl.total_qty -= delta;
      res.accepted = true;
      res.remaining_qty = new_qty;
      return res;
    }

    const Side side = node.side;
    const TraderId tid = node.trader_id;
    (void)index_.erase(order_id);
    unlink_node(idx);
    free_node(idx);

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
    return add_order(repl, std::forward<TradeSink>(sink));
  }

  [[nodiscard]] TopOfBook top_of_book() const noexcept {
    TopOfBook tob{};
    if (best_bid_tick_ != kNoTick) {
      tob.best_bid = cfg_.min_price + static_cast<Price>(best_bid_tick_);
      tob.best_bid_qty = bid_levels_[best_bid_tick_].total_qty;
    }
    if (best_ask_tick_ != kNoTick) {
      tob.best_ask = cfg_.min_price + static_cast<Price>(best_ask_tick_);
      tob.best_ask_qty = ask_levels_[best_ask_tick_].total_qty;
    }
    return tob;
  }

  // Zero-allocation L2 depth snapshot into caller-supplied buffer.
  std::size_t top_levels_into(Side side, PriceLevelSnapshot* out,
                              std::size_t max_levels) const noexcept {
    std::size_t n = 0;
    if (side == Side::Buy) {
      for (std::size_t tick = best_bid_tick_; tick != kNoTick && n < max_levels;
           tick = bid_bitmap_.find_prev(tick)) {
        const PriceLevel& lvl = bid_levels_[tick];
        out[n++] = {cfg_.min_price + static_cast<Price>(tick), lvl.total_qty, lvl.order_count};
      }
    } else {
      for (std::size_t tick = best_ask_tick_; tick != kNoTick && n < max_levels;
           tick = ask_bitmap_.find_next(tick)) {
        const PriceLevel& lvl = ask_levels_[tick];
        out[n++] = {cfg_.min_price + static_cast<Price>(tick), lvl.total_qty, lvl.order_count};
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
  [[nodiscard]] std::size_t bid_level_count() const noexcept { return bid_level_count_; }
  [[nodiscard]] std::size_t ask_level_count() const noexcept { return ask_level_count_; }

  [[nodiscard]] std::uint64_t book_checksum() const noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (std::size_t tick = best_bid_tick_; tick != kNoTick; tick = bid_bitmap_.find_prev(tick)) {
      const Price px = cfg_.min_price + static_cast<Price>(tick);
      for (std::uint32_t cur = bid_levels_[tick].head; cur != kNullIdx; cur = pool_[cur].next) {
        h = fnv1a_mix(h, static_cast<std::uint64_t>(px));
        h = fnv1a_mix(h, pool_[cur].id);
        h = fnv1a_mix(h, pool_[cur].qty);
      }
    }
    h = fnv1a_mix(h, 0xFFFFFFFFFFFFFFFFULL);
    for (std::size_t tick = best_ask_tick_; tick != kNoTick; tick = ask_bitmap_.find_next(tick)) {
      const Price px = cfg_.min_price + static_cast<Price>(tick);
      for (std::uint32_t cur = ask_levels_[tick].head; cur != kNullIdx; cur = pool_[cur].next) {
        h = fnv1a_mix(h, static_cast<std::uint64_t>(px));
        h = fnv1a_mix(h, pool_[cur].id);
        h = fnv1a_mix(h, pool_[cur].qty);
      }
    }
    return h;
  }

  [[nodiscard]] bool verify_invariants() const noexcept {
    if (best_bid_tick_ != kNoTick && best_ask_tick_ != kNoTick) {
      if (best_bid_tick_ >= best_ask_tick_) return false;
    }
    if (best_bid_tick_ != bid_bitmap_.find_last()) return false;
    if (best_ask_tick_ != ask_bitmap_.find_first()) return false;

    std::size_t counted_orders = 0;
    std::size_t counted_bid_lvls = 0;
    std::size_t counted_ask_lvls = 0;

    auto check_side = [&](const std::vector<PriceLevel>& levels, const HierarchicalBitmap& bm,
                          Side expected_side, std::size_t& lvl_counter) -> bool {
      for (std::size_t t = 0; t < num_ticks_; ++t) {
        const PriceLevel& lvl = levels[t];
        const bool bit = bm.test(t);
        if (lvl.order_count == 0) {
          if (bit || lvl.head != kNullIdx || lvl.tail != kNullIdx || lvl.total_qty != 0) {
            return false;
          }
          continue;
        }
        if (!bit || lvl.head == kNullIdx || lvl.tail == kNullIdx) return false;
        ++lvl_counter;

        Qty sum_qty = 0;
        std::uint32_t count = 0;
        std::uint32_t prev = kNullIdx;
        for (std::uint32_t cur = lvl.head; cur != kNullIdx; cur = pool_[cur].next) {
          const OrderNode& n = pool_[cur];
          if (n.prev != prev || n.side != expected_side || n.tick != t || n.qty == 0) {
            return false;
          }
          if (index_.find(n.id) != cur) return false;
          sum_qty += n.qty;
          ++count;
          prev = cur;
        }
        if (prev != lvl.tail || count != lvl.order_count || sum_qty != lvl.total_qty) {
          return false;
        }
        counted_orders += count;
      }
      return true;
    };

    if (!check_side(bid_levels_, bid_bitmap_, Side::Buy, counted_bid_lvls)) return false;
    if (!check_side(ask_levels_, ask_bitmap_, Side::Sell, counted_ask_lvls)) return false;
    if (counted_orders != index_.size()) return false;
    if (counted_bid_lvls != bid_level_count_ || counted_ask_lvls != ask_level_count_) return false;
    return true;
  }

 private:
  static constexpr std::size_t kNoTick = HierarchicalBitmap::kNone;

  // Compact 48-byte intrusive node (zero heap pointers).
  struct OrderNode {
    OrderId       id        = kInvalidOrderId;
    Qty           qty       = 0;
    Timestamp     timestamp = 0;
    std::uint32_t tick      = 0;
    std::uint32_t prev      = kNullIdx;
    std::uint32_t next      = kNullIdx;
    TraderId      trader_id = kNoTraderId;
    Side          side      = Side::Buy;
  };

  struct PriceLevel {
    Qty           total_qty   = 0;
    std::uint32_t head        = kNullIdx;
    std::uint32_t tail        = kNullIdx;
    std::uint32_t order_count = 0;
  };

  static std::size_t validate_tick_count(const Config& cfg) {
    if (cfg.max_price < cfg.min_price) {
      throw std::invalid_argument("PoolBook: max_price must be >= min_price");
    }
    const std::size_t ticks = static_cast<std::size_t>(cfg.max_price - cfg.min_price) + 1;
    if (ticks > HierarchicalBitmap::kMaxTicks) {
      throw std::invalid_argument("PoolBook: tick span exceeds 262,144");
    }
    if (cfg.max_orders == 0 || cfg.max_orders >= static_cast<std::size_t>(kNullIdx)) {
      throw std::invalid_argument("PoolBook: invalid max_orders");
    }
    return ticks;
  }

  void init_free_list() noexcept {
    const std::uint32_t n = static_cast<std::uint32_t>(pool_.size());
    for (std::uint32_t i = 0; i + 1 < n; ++i) {
      pool_[i].next = i + 1;
    }
    pool_[n - 1].next = kNullIdx;
    free_head_ = 0;
  }

  [[nodiscard]] std::uint32_t alloc_node() noexcept {
    const std::uint32_t idx = free_head_;
    free_head_ = pool_[idx].next;
    return idx;
  }

  void free_node(std::uint32_t idx) noexcept {
    pool_[idx].next = free_head_;
    free_head_ = idx;
  }

  [[nodiscard]] bool would_cross(Side side, std::size_t tick) const noexcept {
    if (side == Side::Buy) {
      return best_ask_tick_ != kNoTick && tick >= best_ask_tick_;
    }
    return best_bid_tick_ != kNoTick && tick <= best_bid_tick_;
  }

  [[nodiscard]] bool can_fill_completely(const OrderRequest& req,
                                         std::size_t limit_tick) const noexcept {
    const bool stp_active = (req.stp_mode != StpMode::None && req.trader_id != kNoTraderId);
    Qty avail = 0;
    auto check_level = [&](const PriceLevel& lvl) -> int {
      // returns 1 if filled, -1 if STP halts, 0 to continue
      if (!stp_active) {
        avail += lvl.total_qty;
        return avail >= req.qty ? 1 : 0;
      }
      for (std::uint32_t cur = lvl.head; cur != kNullIdx; cur = pool_[cur].next) {
        const OrderNode& o = pool_[cur];
        if (o.trader_id == req.trader_id) {
          if (req.stp_mode == StpMode::CancelNewest || req.stp_mode == StpMode::CancelBoth) {
            return -1;
          }
          continue;
        }
        avail += o.qty;
        if (avail >= req.qty) return 1;
      }
      return 0;
    };

    if (req.side == Side::Buy) {
      for (std::size_t t = best_ask_tick_; t != kNoTick && t <= limit_tick;
           t = ask_bitmap_.find_next(t)) {
        const int st = check_level(ask_levels_[t]);
        if (st != 0) return st > 0;
      }
    } else {
      for (std::size_t t = best_bid_tick_; t != kNoTick && t >= limit_tick;
           t = bid_bitmap_.find_prev(t)) {
        const int st = check_level(bid_levels_[t]);
        if (st != 0) return st > 0;
      }
    }
    return false;
  }

  void pop_head_node(PriceLevel& lvl, std::uint32_t maker_idx) noexcept {
    const std::uint32_t next_idx = pool_[maker_idx].next;
    lvl.head = next_idx;
    if (next_idx != kNullIdx) {
      pool_[next_idx].prev = kNullIdx;
    } else {
      lvl.tail = kNullIdx;
    }
    --lvl.order_count;
    free_node(maker_idx);
  }

  template <typename TradeSink>
  void match_buy(const OrderRequest& req, std::size_t limit_tick, Qty& remaining, OrderResult& res,
                 bool& stp_halted, TradeSink& sink) noexcept {
    const bool stp_active = (req.stp_mode != StpMode::None && req.trader_id != kNoTraderId);
    while (remaining > 0 && !stp_halted && best_ask_tick_ != kNoTick) {
      if (req.type != OrderType::Market && best_ask_tick_ > limit_tick) {
        break;
      }
      const std::size_t tick = best_ask_tick_;
      const Price maker_px = cfg_.min_price + static_cast<Price>(tick);
      PriceLevel& lvl = ask_levels_[tick];

      while (remaining > 0 && !stp_halted && lvl.head != kNullIdx) {
        const std::uint32_t maker_idx = lvl.head;
        OrderNode& maker = pool_[maker_idx];

        if (stp_active && maker.trader_id == req.trader_id) [[unlikely]] {
          if (req.stp_mode == StpMode::CancelNewest) {
            remaining = 0;
            stp_halted = true;
            ++res.stp_cancels;
            res.reject = RejectReason::SelfTradePrevented;
            break;
          }
          if (req.stp_mode == StpMode::CancelOldest) {
            lvl.total_qty -= maker.qty;
            (void)index_.erase(maker.id);
            pop_head_node(lvl, maker_idx);
            ++res.stp_cancels;
            continue;
          }
          lvl.total_qty -= maker.qty;
          (void)index_.erase(maker.id);
          pop_head_node(lvl, maker_idx);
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

        sink(Trade{req.timestamp, maker.id, req.order_id, maker_px, fill, Side::Buy});

        if (maker.qty == 0) {
          (void)index_.erase(maker.id);
          pop_head_node(lvl, maker_idx);
        }
      }

      if (lvl.order_count == 0) {
        ask_bitmap_.clear(tick);
        --ask_level_count_;
        best_ask_tick_ = ask_bitmap_.find_first();
      }
    }
  }

  template <typename TradeSink>
  void match_sell(const OrderRequest& req, std::size_t limit_tick, Qty& remaining, OrderResult& res,
                  bool& stp_halted, TradeSink& sink) noexcept {
    const bool stp_active = (req.stp_mode != StpMode::None && req.trader_id != kNoTraderId);
    while (remaining > 0 && !stp_halted && best_bid_tick_ != kNoTick) {
      if (req.type != OrderType::Market && best_bid_tick_ < limit_tick) {
        break;
      }
      const std::size_t tick = best_bid_tick_;
      const Price maker_px = cfg_.min_price + static_cast<Price>(tick);
      PriceLevel& lvl = bid_levels_[tick];

      while (remaining > 0 && !stp_halted && lvl.head != kNullIdx) {
        const std::uint32_t maker_idx = lvl.head;
        OrderNode& maker = pool_[maker_idx];

        if (stp_active && maker.trader_id == req.trader_id) [[unlikely]] {
          if (req.stp_mode == StpMode::CancelNewest) {
            remaining = 0;
            stp_halted = true;
            ++res.stp_cancels;
            res.reject = RejectReason::SelfTradePrevented;
            break;
          }
          if (req.stp_mode == StpMode::CancelOldest) {
            lvl.total_qty -= maker.qty;
            (void)index_.erase(maker.id);
            pop_head_node(lvl, maker_idx);
            ++res.stp_cancels;
            continue;
          }
          lvl.total_qty -= maker.qty;
          (void)index_.erase(maker.id);
          pop_head_node(lvl, maker_idx);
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

        sink(Trade{req.timestamp, maker.id, req.order_id, maker_px, fill, Side::Sell});

        if (maker.qty == 0) {
          (void)index_.erase(maker.id);
          pop_head_node(lvl, maker_idx);
        }
      }

      if (lvl.order_count == 0) {
        bid_bitmap_.clear(tick);
        --bid_level_count_;
        best_bid_tick_ = bid_bitmap_.find_last();
      }
    }
  }

  OrderResult insert_resting_single_probe(OrderId id, Side side, std::size_t tick, Qty qty,
                                          Timestamp ts, TraderId tid) noexcept {
    OrderResult res{};
    res.order_id = id;
    if (free_head_ == kNullIdx) [[unlikely]] {
      res.reject = (index_.find(id) != FlatOrderMap::kNotFound) ? RejectReason::DuplicateOrderId
                                                                : RejectReason::PoolExhausted;
      return res;
    }
    const std::uint32_t idx = free_head_;
    if (!index_.insert(id, idx)) [[unlikely]] {
      res.reject = RejectReason::DuplicateOrderId;
      return res;
    }
    free_head_ = pool_[idx].next;
    link_new_node(idx, id, side, tick, qty, ts, tid);
    res.accepted = true;
    res.remaining_qty = qty;
    return res;
  }

  void insert_resting(OrderId id, Side side, std::size_t tick, Qty qty, Timestamp ts,
                      TraderId tid) noexcept {
    const std::uint32_t idx = alloc_node();
    link_new_node(idx, id, side, tick, qty, ts, tid);
    const bool ok = index_.insert(id, idx);
    assert(ok);
    (void)ok;
  }

  void link_new_node(std::uint32_t idx, OrderId id, Side side, std::size_t tick, Qty qty,
                     Timestamp ts, TraderId tid) noexcept {
    OrderNode& node = pool_[idx];
    node.id = id;
    node.qty = qty;
    node.timestamp = ts;
    node.tick = static_cast<std::uint32_t>(tick);
    node.trader_id = tid;
    node.side = side;
    node.next = kNullIdx;

    PriceLevel& lvl = (side == Side::Buy) ? bid_levels_[tick] : ask_levels_[tick];
    if (lvl.order_count == 0) {
      node.prev = kNullIdx;
      lvl.head = idx;
      lvl.tail = idx;
      if (side == Side::Buy) {
        bid_bitmap_.set(tick);
        ++bid_level_count_;
        if (best_bid_tick_ == kNoTick || tick > best_bid_tick_) {
          best_bid_tick_ = tick;
        }
      } else {
        ask_bitmap_.set(tick);
        ++ask_level_count_;
        if (best_ask_tick_ == kNoTick || tick < best_ask_tick_) {
          best_ask_tick_ = tick;
        }
      }
    } else {
      node.prev = lvl.tail;
      pool_[lvl.tail].next = idx;
      lvl.tail = idx;
    }

    lvl.total_qty += qty;
    ++lvl.order_count;
  }

  void unlink_node(std::uint32_t idx) noexcept {
    const OrderNode& node = pool_[idx];
    const std::size_t tick = node.tick;
    PriceLevel& lvl = (node.side == Side::Buy) ? bid_levels_[tick] : ask_levels_[tick];

    if (node.prev != kNullIdx) {
      pool_[node.prev].next = node.next;
    } else {
      lvl.head = node.next;
    }
    if (node.next != kNullIdx) {
      pool_[node.next].prev = node.prev;
    } else {
      lvl.tail = node.prev;
    }

    lvl.total_qty -= node.qty;
    --lvl.order_count;

    if (lvl.order_count == 0) {
      if (node.side == Side::Buy) {
        bid_bitmap_.clear(tick);
        --bid_level_count_;
        if (best_bid_tick_ == tick) {
          best_bid_tick_ = bid_bitmap_.find_last();
        }
      } else {
        ask_bitmap_.clear(tick);
        --ask_level_count_;
        if (best_ask_tick_ == tick) {
          best_ask_tick_ = ask_bitmap_.find_first();
        }
      }
    }
  }

  Config                  cfg_;
  std::size_t             num_ticks_       = 0;
  std::vector<PriceLevel> bid_levels_;
  std::vector<PriceLevel> ask_levels_;
  HierarchicalBitmap      bid_bitmap_;
  HierarchicalBitmap      ask_bitmap_;
  std::vector<OrderNode>  pool_;
  FlatOrderMap            index_;
  std::uint32_t           free_head_       = kNullIdx;
  std::size_t             bid_level_count_ = 0;
  std::size_t             ask_level_count_ = 0;
  std::size_t             best_bid_tick_   = kNoTick;
  std::size_t             best_ask_tick_   = kNoTick;
};

}  // namespace lob
