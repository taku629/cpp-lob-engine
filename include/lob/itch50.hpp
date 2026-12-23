#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <span>
#include <vector>

#include "lob/types.hpp"

namespace lob::itch50 {

// Official NASDAQ TotalView-ITCH 5.0 big-endian wire sizes (excluding 2-byte length prefix).
inline constexpr std::size_t kSizeAddOrder        = 36;  // 'A'
inline constexpr std::size_t kSizeAddOrderMpid    = 40;  // 'F'
inline constexpr std::size_t kSizeOrderExecuted   = 31;  // 'E'
inline constexpr std::size_t kSizeOrderExecPrice  = 36;  // 'C'
inline constexpr std::size_t kSizeOrderCancel     = 23;  // 'X'
inline constexpr std::size_t kSizeOrderDelete     = 19;  // 'D'
inline constexpr std::size_t kSizeOrderReplace    = 35;  // 'U'

// Big-endian unaligned readers (compiled to single mov + bswap on x86_64).
[[nodiscard]] inline std::uint16_t read_be16(const std::uint8_t* p) noexcept {
  std::uint16_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return __builtin_bswap16(v);
}

[[nodiscard]] inline std::uint32_t read_be32(const std::uint8_t* p) noexcept {
  std::uint32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return __builtin_bswap32(v);
}

[[nodiscard]] inline std::uint64_t read_be48(const std::uint8_t* p) noexcept {
  return (static_cast<std::uint64_t>(p[0]) << 40U) | (static_cast<std::uint64_t>(p[1]) << 32U) |
         (static_cast<std::uint64_t>(p[2]) << 24U) | (static_cast<std::uint64_t>(p[3]) << 16U) |
         (static_cast<std::uint64_t>(p[4]) << 8U) | static_cast<std::uint64_t>(p[5]);
}

[[nodiscard]] inline std::uint64_t read_be64(const std::uint8_t* p) noexcept {
  std::uint64_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return __builtin_bswap64(v);
}

inline void write_be16(std::uint8_t* p, std::uint16_t v) noexcept {
  const std::uint16_t be = __builtin_bswap16(v);
  std::memcpy(p, &be, sizeof(be));
}

inline void write_be32(std::uint8_t* p, std::uint32_t v) noexcept {
  const std::uint32_t be = __builtin_bswap32(v);
  std::memcpy(p, &be, sizeof(be));
}

inline void write_be48(std::uint8_t* p, std::uint64_t v) noexcept {
  p[0] = static_cast<std::uint8_t>((v >> 40U) & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 32U) & 0xFFU);
  p[2] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
  p[3] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
  p[4] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  p[5] = static_cast<std::uint8_t>(v & 0xFFU);
}

inline void write_be64(std::uint8_t* p, std::uint64_t v) noexcept {
  const std::uint64_t be = __builtin_bswap64(v);
  std::memcpy(p, &be, sizeof(be));
}

struct ReplayStats {
  std::uint64_t total_msgs   = 0;
  std::uint64_t add_msgs     = 0;
  std::uint64_t exec_msgs    = 0;
  std::uint64_t cancel_msgs  = 0;
  std::uint64_t delete_msgs  = 0;
  std::uint64_t replace_msgs = 0;
  std::uint64_t skipped_msgs = 0;
};

// Zero-allocation NASDAQ ITCH 5.0 length-prefixed binary stream decoder & book updater.
// Price scaling: ITCH prices are 4-decimal integer dollars ($0.0001). Divide by tick_size_4dp
// (e.g. 100 for $0.01 penny ticks) to map into integer book ticks.
template <typename Book, typename TradeSink = NullTradeSink>
ReplayStats replay_stream(std::span<const std::uint8_t> bytes, Book& book,
                          std::uint16_t target_locate = 0, std::uint32_t tick_size_4dp = 100,
                          TradeSink&& sink = {}) noexcept {
  ReplayStats st{};
  std::size_t off = 0;
  const std::size_t n = bytes.size();

  while (off + 2 <= n) {
    const std::uint16_t msg_len = read_be16(bytes.data() + off);
    off += 2;
    if (msg_len == 0 || off + msg_len > n) {
      break;
    }

    const std::uint8_t* p = bytes.data() + off;
    off += msg_len;
    ++st.total_msgs;

    if (msg_len < 11) {
      ++st.skipped_msgs;
      continue;
    }

    const char type = static_cast<char>(p[0]);
    const std::uint16_t locate = read_be16(p + 1);
    if (target_locate != 0 && locate != target_locate) {
      ++st.skipped_msgs;
      continue;
    }
    const Timestamp ts = read_be48(p + 5);

    switch (type) {
      case 'A':
      case 'F': {
        if ((type == 'A' && msg_len < kSizeAddOrder) ||
            (type == 'F' && msg_len < kSizeAddOrderMpid)) {
          ++st.skipped_msgs;
          break;
        }
        const OrderId ref = read_be64(p + 11);
        const Side side = (p[19] == 'B') ? Side::Buy : Side::Sell;
        const Qty shares = read_be32(p + 20);
        const Price px_ticks = static_cast<Price>(read_be32(p + 32) / tick_size_4dp);
        OrderRequest req{};
        req.timestamp = ts;
        req.order_id = ref;
        req.price = px_ticks;
        req.qty = shares;
        req.action = ActionType::Add;
        req.side = side;
        req.type = OrderType::Limit;
        (void)book.add_order(req, sink);
        ++st.add_msgs;
        break;
      }
      case 'E':
      case 'C': {
        if ((type == 'E' && msg_len < kSizeOrderExecuted) ||
            (type == 'C' && msg_len < kSizeOrderExecPrice)) {
          ++st.skipped_msgs;
          break;
        }
        const OrderId ref = read_be64(p + 11);
        const Qty exec_shares = read_be32(p + 19);
        (void)book.reduce_order(ref, exec_shares);
        ++st.exec_msgs;
        break;
      }
      case 'X': {
        if (msg_len < kSizeOrderCancel) {
          ++st.skipped_msgs;
          break;
        }
        const OrderId ref = read_be64(p + 11);
        const Qty cancel_shares = read_be32(p + 19);
        (void)book.reduce_order(ref, cancel_shares);
        ++st.cancel_msgs;
        break;
      }
      case 'D': {
        if (msg_len < kSizeOrderDelete) {
          ++st.skipped_msgs;
          break;
        }
        const OrderId ref = read_be64(p + 11);
        (void)book.cancel_order(ref);
        ++st.delete_msgs;
        break;
      }
      case 'U': {
        if (msg_len < kSizeOrderReplace) {
          ++st.skipped_msgs;
          break;
        }
        const OrderId orig_ref = read_be64(p + 11);
        const OrderId new_ref = read_be64(p + 19);
        const Qty shares = read_be32(p + 27);
        const Price px_ticks = static_cast<Price>(read_be32(p + 31) / tick_size_4dp);
        (void)book.replace_order_id(orig_ref, new_ref, px_ticks, shares, ts, sink);
        ++st.replace_msgs;
        break;
      }
      default:
        ++st.skipped_msgs;
        break;
    }
  }
  return st;
}

// Encoders for generating authentic ITCH 5.0 binary test & benchmark streams.
inline void append_add_order(std::vector<std::uint8_t>& out, std::uint16_t locate, Timestamp ts,
                             OrderId ref, Side side, std::uint32_t shares,
                             std::uint32_t price_4dp, const char stock8[8] = "AAPL    ") {
  const std::size_t pos = out.size();
  out.resize(pos + 2 + kSizeAddOrder, 0);
  std::uint8_t* p = out.data() + pos;
  write_be16(p, static_cast<std::uint16_t>(kSizeAddOrder));
  p += 2;
  p[0] = 'A';
  write_be16(p + 1, locate);
  write_be16(p + 3, 0);
  write_be48(p + 5, ts);
  write_be64(p + 11, ref);
  p[19] = (side == Side::Buy) ? 'B' : 'S';
  write_be32(p + 20, shares);
  std::memcpy(p + 24, stock8, 8);
  write_be32(p + 32, price_4dp);
}

inline void append_order_executed(std::vector<std::uint8_t>& out, std::uint16_t locate,
                                  Timestamp ts, OrderId ref, std::uint32_t exec_shares,
                                  std::uint64_t match_num) {
  const std::size_t pos = out.size();
  out.resize(pos + 2 + kSizeOrderExecuted, 0);
  std::uint8_t* p = out.data() + pos;
  write_be16(p, static_cast<std::uint16_t>(kSizeOrderExecuted));
  p += 2;
  p[0] = 'E';
  write_be16(p + 1, locate);
  write_be48(p + 5, ts);
  write_be64(p + 11, ref);
  write_be32(p + 19, exec_shares);
  write_be64(p + 23, match_num);
}

inline void append_order_cancel(std::vector<std::uint8_t>& out, std::uint16_t locate, Timestamp ts,
                                OrderId ref, std::uint32_t cancel_shares) {
  const std::size_t pos = out.size();
  out.resize(pos + 2 + kSizeOrderCancel, 0);
  std::uint8_t* p = out.data() + pos;
  write_be16(p, static_cast<std::uint16_t>(kSizeOrderCancel));
  p += 2;
  p[0] = 'X';
  write_be16(p + 1, locate);
  write_be48(p + 5, ts);
  write_be64(p + 11, ref);
  write_be32(p + 19, cancel_shares);
}

inline void append_order_delete(std::vector<std::uint8_t>& out, std::uint16_t locate, Timestamp ts,
                                OrderId ref) {
  const std::size_t pos = out.size();
  out.resize(pos + 2 + kSizeOrderDelete, 0);
  std::uint8_t* p = out.data() + pos;
  write_be16(p, static_cast<std::uint16_t>(kSizeOrderDelete));
  p += 2;
  p[0] = 'D';
  write_be16(p + 1, locate);
  write_be48(p + 5, ts);
  write_be64(p + 11, ref);
}

inline void append_order_replace(std::vector<std::uint8_t>& out, std::uint16_t locate,
                                 Timestamp ts, OrderId orig_ref, OrderId new_ref,
                                 std::uint32_t shares, std::uint32_t price_4dp) {
  const std::size_t pos = out.size();
  out.resize(pos + 2 + kSizeOrderReplace, 0);
  std::uint8_t* p = out.data() + pos;
  write_be16(p, static_cast<std::uint16_t>(kSizeOrderReplace));
  p += 2;
  p[0] = 'U';
  write_be16(p + 1, locate);
  write_be48(p + 5, ts);
  write_be64(p + 11, orig_ref);
  write_be64(p + 19, new_ref);
  write_be32(p + 27, shares);
  write_be32(p + 31, price_4dp);
}

// Generates a realistic NASDAQ ITCH 5.0 binary feed stream (A/E/X/D/U mix) in memory.
[[nodiscard]] inline std::vector<std::uint8_t> generate_sample_itch_stream(
    std::size_t num_msgs, std::uint16_t locate = 1, std::uint64_t seed = 5050) {
  std::mt19937_64 rng(seed);
  std::uniform_real_distribution<double> u01(0.0, 1.0);
  std::geometric_distribution<int> depth_dist(0.30);

  std::vector<std::uint8_t> buf;
  buf.reserve(num_msgs * 32);

  struct LiveOrd {
    OrderId       ref;
    Side          side;
    std::uint32_t px_ticks;
    std::uint32_t qty;
  };
  std::vector<LiveOrd> live;
  live.reserve(8192);

  OrderId next_ref = 1;
  std::uint64_t match_num = 1;
  Timestamp ts = 34'200'000'000'000ULL;  // 09:30:00.000000000
  std::uint32_t mid_ticks = 18'500;      // $185.00 in penny ticks

  // Seed 1,000 orders per side
  for (int i = 0; i < 1000; ++i) {
    const std::uint32_t bp = mid_ticks - 1U - static_cast<std::uint32_t>(depth_dist(rng) % 100);
    const std::uint32_t bq = 100U * (1U + static_cast<std::uint32_t>(rng() % 10));
    append_add_order(buf, locate, ts, next_ref, Side::Buy, bq, bp * 100U);
    live.push_back({next_ref++, Side::Buy, bp, bq});
    ts += 100;

    const std::uint32_t ap = mid_ticks + 1U + static_cast<std::uint32_t>(depth_dist(rng) % 100);
    const std::uint32_t aq = 100U * (1U + static_cast<std::uint32_t>(rng() % 10));
    append_add_order(buf, locate, ts, next_ref, Side::Sell, aq, ap * 100U);
    live.push_back({next_ref++, Side::Sell, ap, aq});
    ts += 100;
  }

  for (std::size_t i = 0; i < num_msgs; ++i) {
    ts += 200 + (rng() % 500);
    if ((i & 127U) == 0U) {
      const int step = static_cast<int>(rng() % 3) - 1;
      mid_ticks = static_cast<std::uint32_t>(
          std::clamp<int>(static_cast<int>(mid_ticks) + step, 15'000, 22'000));
    }

    const double r = u01(rng);
    if (r < 0.44 || live.size() < 400) {
      // Add Order 'A'
      const Side side = (rng() & 1U) == 0U ? Side::Buy : Side::Sell;
      const std::uint32_t d = 1U + static_cast<std::uint32_t>(depth_dist(rng) % 80);
      const std::uint32_t px = (side == Side::Buy) ? (mid_ticks - d) : (mid_ticks + d);
      const std::uint32_t qty = 100U * (1U + static_cast<std::uint32_t>(rng() % 10));
      append_add_order(buf, locate, ts, next_ref, side, qty, px * 100U);
      live.push_back({next_ref++, side, px, qty});
    } else if (r < 0.78) {
      // Order Delete 'D'
      const std::size_t idx = rng() % live.size();
      append_order_delete(buf, locate, ts, live[idx].ref);
      live[idx] = live.back();
      live.pop_back();
    } else if (r < 0.88) {
      // Order Replace 'U' (new ref ID!)
      const std::size_t idx = rng() % live.size();
      LiveOrd& o = live[idx];
      const OrderId new_ref = next_ref++;
      const std::uint32_t d = 1U + static_cast<std::uint32_t>(depth_dist(rng) % 60);
      const std::uint32_t new_px = (o.side == Side::Buy) ? (mid_ticks - d) : (mid_ticks + d);
      const std::uint32_t new_qty = 100U * (1U + static_cast<std::uint32_t>(rng() % 8));
      append_order_replace(buf, locate, ts, o.ref, new_ref, new_qty, new_px * 100U);
      o.ref = new_ref;
      o.px_ticks = new_px;
      o.qty = new_qty;
    } else if (r < 0.94) {
      // Partial Cancel 'X'
      const std::size_t idx = rng() % live.size();
      LiveOrd& o = live[idx];
      const std::uint32_t c_qty = (o.qty > 100U) ? 100U : o.qty;
      append_order_cancel(buf, locate, ts, o.ref, c_qty);
      if (c_qty >= o.qty) {
        live[idx] = live.back();
        live.pop_back();
      } else {
        o.qty -= c_qty;
      }
    } else {
      // Order Executed 'E'
      const std::size_t idx = rng() % live.size();
      LiveOrd& o = live[idx];
      const std::uint32_t e_qty = (o.qty > 100U) ? 100U : o.qty;
      append_order_executed(buf, locate, ts, o.ref, e_qty, match_num++);
      if (e_qty >= o.qty) {
        live[idx] = live.back();
        live.pop_back();
      } else {
        o.qty -= e_qty;
      }
    }
  }
  return buf;
}

}  // namespace lob::itch50
