#pragma once

#include <cstdint>
#include <limits>
#include <vector>

namespace lob {

using OrderId   = std::uint64_t;
using Price     = std::int64_t;   // Integer ticks (never floating point)
using Qty       = std::uint64_t;
using Timestamp = std::uint64_t;  // Nanoseconds since epoch / synthetic clock
using SeqNum    = std::uint64_t;
using TraderId  = std::uint32_t;

inline constexpr Price    kInvalidPrice   = std::numeric_limits<Price>::min();
inline constexpr OrderId  kInvalidOrderId = 0;
inline constexpr TraderId kNoTraderId     = 0;

enum class Side : std::uint8_t {
  Buy  = 0,
  Sell = 1,
};

[[nodiscard]] constexpr Side opposite_side(Side s) noexcept {
  return s == Side::Buy ? Side::Sell : Side::Buy;
}

enum class OrderType : std::uint8_t {
  Limit    = 0,  // Good-Till-Cancel (GTC)
  IOC      = 1,  // Immediate-Or-Cancel
  FOK      = 2,  // Fill-Or-Kill (atomic all-or-nothing)
  PostOnly = 3,  // Maker-only (reject if marketable)
  Market   = 4,  // Sweeps resting liquidity immediately, remainder canceled
};

enum class StpMode : std::uint8_t {
  None         = 0,  // Self-trade allowed (default for anonymous feed replay)
  CancelNewest = 1,  // Cancel incoming aggressor remainder on self-trade
  CancelOldest = 2,  // Cancel resting maker order and continue matching
  CancelBoth   = 3,  // Cancel both resting maker and incoming aggressor remainder
};

enum class RejectReason : std::uint8_t {
  None               = 0,
  InvalidQuantity    = 1,
  InvalidPrice       = 2,
  PriceOutOfRange    = 3,
  DuplicateOrderId   = 4,
  UnknownOrderId     = 5,
  PoolExhausted      = 6,
  PostOnlyWouldCross = 7,
  FokInsufficientQty = 8,
  SelfTradePrevented = 9,
};

enum class ActionType : std::uint8_t {
  Add    = 0,
  Cancel = 1,
  Modify = 2,
};

struct OrderRequest {
  Timestamp  timestamp = 0;
  OrderId    order_id  = kInvalidOrderId;
  Price      price     = 0;
  Qty        qty       = 0;
  ActionType action    = ActionType::Add;
  Side       side      = Side::Buy;
  OrderType  type      = OrderType::Limit;
  StpMode    stp_mode  = StpMode::None;
  TraderId   trader_id = kNoTraderId;
  Qty        peak_qty  = 0;  // 0 = fully visible; >0 = Iceberg max displayed tip size
};

struct Trade {
  Timestamp timestamp      = 0;
  OrderId   maker_order_id = kInvalidOrderId;
  OrderId   taker_order_id = kInvalidOrderId;
  Price     price          = 0;
  Qty       qty            = 0;
  Side      aggressor_side = Side::Buy;
};

struct OrderResult {
  OrderId       order_id      = kInvalidOrderId;
  Qty           filled_qty    = 0;
  Qty           remaining_qty = 0;
  RejectReason  reject        = RejectReason::None;
  bool          accepted      = false;
  std::uint32_t trade_count   = 0;
  std::uint32_t stp_cancels   = 0;
};

struct PriceLevelSnapshot {
  Price         price       = 0;
  Qty           total_qty   = 0;
  std::uint32_t order_count = 0;
};

struct TopOfBook {
  Price best_bid     = kInvalidPrice;
  Qty   best_bid_qty = 0;
  Price best_ask     = kInvalidPrice;
  Qty   best_ask_qty = 0;

  [[nodiscard]] bool has_bid() const noexcept { return best_bid != kInvalidPrice; }
  [[nodiscard]] bool has_ask() const noexcept { return best_ask != kInvalidPrice; }
  [[nodiscard]] bool is_two_sided() const noexcept { return has_bid() && has_ask(); }
  [[nodiscard]] Price spread() const noexcept {
    return is_two_sided() ? (best_ask - best_bid) : kInvalidPrice;
  }
};

// Null trade callback for zero-overhead benchmarking.
struct NullTradeSink {
  void operator()(const Trade&) const noexcept {}
};

// Vector-backed trade recorder for testing and differential verification.
struct VectorTradeSink {
  std::vector<Trade> trades;

  void clear() noexcept { trades.clear(); }
  void operator()(const Trade& t) { trades.push_back(t); }
};

// Counting trade sink (tracks volume/count without allocating).
struct CountingTradeSink {
  std::uint64_t count      = 0;
  Qty           total_qty  = 0;
  std::uint64_t hash_state = 14695981039346656037ULL;  // FNV-1a offset basis

  void operator()(const Trade& t) noexcept {
    ++count;
    total_qty += t.qty;
    hash_mix(t.maker_order_id);
    hash_mix(t.taker_order_id);
    hash_mix(static_cast<std::uint64_t>(t.price));
    hash_mix(t.qty);
    hash_mix(static_cast<std::uint64_t>(t.aggressor_side));
  }

 private:
  void hash_mix(std::uint64_t v) noexcept {
    hash_state ^= v;
    hash_state *= 1099511628211ULL;
  }
};

// Helper FNV-1a mix for deterministic book state checksums.
[[nodiscard]] inline constexpr std::uint64_t fnv1a_mix(std::uint64_t h,
                                                       std::uint64_t v) noexcept {
  h ^= v;
  h *= 1099511628211ULL;
  return h;
}

}  // namespace lob
