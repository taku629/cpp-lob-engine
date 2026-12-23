#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <random>
#include <vector>

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif

#include "lob/types.hpp"

namespace lob {

struct WorkloadConfig {
  std::size_t   num_events     = 1'000'000;
  std::size_t   seed_orders    = 2'000;   // Initial resting liquidity on each side
  Price         min_price      = 90'000;
  Price         max_price      = 110'000;
  Price         initial_mid    = 100'000;
  double        cancel_prob    = 0.42;    // ~42% cancels, ~10% modifies, ~48% adds (realistic L3)
  double        modify_prob    = 0.10;
  double        crossing_prob  = 0.14;    // Fraction of adds that cross/sweep spread
  double        ioc_prob       = 0.05;
  double        fok_prob       = 0.03;
  double        post_only_prob = 0.08;
  double        market_prob    = 0.03;
  std::uint64_t seed           = 42;
};

// Generates a realistic L3 order-flow stream with:
//   - Power-law clustering near the touch (most quotes within 1-15 ticks of mid)
//   - Drifting mid-price (random walk reflecting order-flow pressure)
//   - High cancel rate targeting both recent and older resting orders
//   - Mixed GTC / IOC / FOK / PostOnly / Market and Modify (size-down + reprice)
[[nodiscard]] inline std::vector<OrderRequest> generate_realistic_workload(
    const WorkloadConfig& cfg) {
  std::mt19937_64 rng(cfg.seed);
  std::uniform_real_distribution<double> u01(0.0, 1.0);
  std::geometric_distribution<int> depth_dist(0.28);  // Concentrated near BBO
  std::uniform_int_distribution<Qty> qty_dist(1, 50);

  std::vector<OrderRequest> events;
  events.reserve(cfg.seed_orders * 2 + cfg.num_events);

  std::vector<OrderId> live_ids;
  live_ids.reserve(cfg.seed_orders * 4);
  std::vector<Price> live_prices;
  live_prices.reserve(cfg.seed_orders * 4);
  std::vector<Qty> live_qtys;
  live_qtys.reserve(cfg.seed_orders * 4);

  OrderId next_id = 1;
  Timestamp ts = 1'000'000'000ULL;
  Price mid = cfg.initial_mid;

  auto clamp_px = [&](Price p) -> Price {
    return std::clamp(p, cfg.min_price + 10, cfg.max_price - 10);
  };

  auto track_live = [&](OrderId id, Price px, Qty qty) {
    live_ids.push_back(id);
    live_prices.push_back(px);
    live_qtys.push_back(qty);
  };

  auto untrack_at = [&](std::size_t idx) {
    live_ids[idx] = live_ids.back();
    live_prices[idx] = live_prices.back();
    live_qtys[idx] = live_qtys.back();
    live_ids.pop_back();
    live_prices.pop_back();
    live_qtys.pop_back();
  };

  // Seed initial two-sided resting book.
  for (std::size_t i = 0; i < cfg.seed_orders; ++i) {
    const int d_bid = 1 + (depth_dist(rng) % 150);
    const Price bpx = clamp_px(mid - d_bid);
    const Qty bq = qty_dist(rng);
    events.push_back({ts, next_id, bpx, bq, ActionType::Add, Side::Buy, OrderType::Limit, StpMode::None, kNoTraderId});
    track_live(next_id, bpx, bq);
    ++next_id;
    ts += 100;

    const int d_ask = 1 + (depth_dist(rng) % 150);
    const Price apx = clamp_px(mid + d_ask);
    const Qty aq = qty_dist(rng);
    events.push_back({ts, next_id, apx, aq, ActionType::Add, Side::Sell, OrderType::Limit, StpMode::None, kNoTraderId});
    track_live(next_id, apx, aq);
    ++next_id;
    ts += 100;
  }

  for (std::size_t i = 0; i < cfg.num_events; ++i) {
    ts += 50 + (rng() % 200);
    // Occasional gentle mid-price drift.
    if ((i & 63U) == 0U) {
      const int step = static_cast<int>(rng() % 3) - 1;
      mid = std::clamp(mid + step, cfg.min_price + 500, cfg.max_price - 500);
    }

    const double r = u01(rng);

    if (r < cfg.cancel_prob && live_ids.size() > cfg.seed_orders / 2) {
      // Bias slightly toward canceling recent orders (typical MM quote churn).
      std::size_t idx = 0;
      if (u01(rng) < 0.65 && live_ids.size() > 64) {
        idx = live_ids.size() - 1 - (rng() % 64);
      } else {
        idx = rng() % live_ids.size();
      }
      const OrderId id = live_ids[idx];
      untrack_at(idx);
      events.push_back({ts, id, 0, 0, ActionType::Cancel, Side::Buy, OrderType::Limit, StpMode::None, kNoTraderId});
      continue;
    }

    if (r < cfg.cancel_prob + cfg.modify_prob && !live_ids.empty()) {
      const std::size_t idx = rng() % live_ids.size();
      const OrderId id = live_ids[idx];
      Price px = live_prices[idx];
      Qty qty = live_qtys[idx];

      if (u01(rng) < 0.65 && qty > 1) {
        // Priority-preserving size reduction.
        qty = 1 + (rng() % (qty - 1));
      } else {
        // Reprice by -2..+2 ticks or size up.
        px = clamp_px(px + static_cast<Price>(rng() % 5) - 2);
        qty = qty_dist(rng);
      }
      live_prices[idx] = px;
      live_qtys[idx] = qty;
      events.push_back({ts, id, px, qty, ActionType::Modify, Side::Buy, OrderType::Limit, StpMode::None, kNoTraderId});
      continue;
    }

    // Add order
    const Side side = (rng() & 1U) == 0U ? Side::Buy : Side::Sell;
    const Qty qty = qty_dist(rng);
    const double tr = u01(rng);

    OrderType type = OrderType::Limit;
    Price px = mid;

    if (tr < cfg.market_prob) {
      type = OrderType::Market;
      px = 0;
    } else if (tr < cfg.market_prob + cfg.ioc_prob) {
      type = OrderType::IOC;
      const int offset = static_cast<int>(rng() % 5);
      px = clamp_px(side == Side::Buy ? (mid + offset) : (mid - offset));
    } else if (tr < cfg.market_prob + cfg.ioc_prob + cfg.fok_prob) {
      type = OrderType::FOK;
      const int offset = static_cast<int>(rng() % 4);
      px = clamp_px(side == Side::Buy ? (mid + offset) : (mid - offset));
    } else if (tr < cfg.market_prob + cfg.ioc_prob + cfg.fok_prob + cfg.post_only_prob) {
      type = OrderType::PostOnly;
      const int d = depth_dist(rng) % 40;
      px = clamp_px(side == Side::Buy ? (mid - d) : (mid + d));
    } else {
      type = OrderType::Limit;
      if (u01(rng) < cfg.crossing_prob) {
        const int cross = 1 + static_cast<int>(rng() % 4);
        px = clamp_px(side == Side::Buy ? (mid + cross) : (mid - cross));
      } else {
        const int d = 1 + (depth_dist(rng) % 120);
        px = clamp_px(side == Side::Buy ? (mid - d) : (mid + d));
      }
    }

    const OrderId id = next_id++;
    events.push_back({ts, id, px, qty, ActionType::Add, side, type, StpMode::None, kNoTraderId});
    if (type == OrderType::Limit || type == OrderType::PostOnly) {
      track_live(id, px, qty);
    }
  }

  return events;
}

struct LatencyStats {
  std::size_t count     = 0;
  double      min_ns    = 0.0;
  double      mean_ns   = 0.0;
  double      p50_ns    = 0.0;
  double      p90_ns    = 0.0;
  double      p99_ns    = 0.0;
  double      p999_ns   = 0.0;
  double      p9999_ns  = 0.0;
  double      max_ns    = 0.0;
  double      mops_sec  = 0.0;  // Million operations per second
};

[[nodiscard]] inline LatencyStats compute_latency_stats(std::vector<std::uint64_t> samples_ns,
                                                        double wall_sec) {
  LatencyStats s{};
  s.count = samples_ns.size();
  if (samples_ns.empty()) return s;

  std::sort(samples_ns.begin(), samples_ns.end());
  auto pct = [&](double p) -> double {
    const double idx = p * static_cast<double>(samples_ns.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(std::floor(idx));
    const std::size_t hi = std::min(samples_ns.size() - 1, lo + 1);
    const double frac = idx - static_cast<double>(lo);
    return static_cast<double>(samples_ns[lo]) * (1.0 - frac) +
           static_cast<double>(samples_ns[hi]) * frac;
  };

  const double sum = std::accumulate(samples_ns.begin(), samples_ns.end(), 0.0);
  s.min_ns = static_cast<double>(samples_ns.front());
  s.mean_ns = sum / static_cast<double>(samples_ns.size());
  s.p50_ns = pct(0.50);
  s.p90_ns = pct(0.90);
  s.p99_ns = pct(0.99);
  s.p999_ns = pct(0.999);
  s.p9999_ns = pct(0.9999);
  s.max_ns = static_cast<double>(samples_ns.back());
  s.mops_sec = (wall_sec > 0.0) ? (static_cast<double>(samples_ns.size()) / wall_sec / 1e6) : 0.0;
  return s;
}

inline bool pin_current_thread(int core_id) noexcept {
#ifdef __linux__
  if (core_id < 0) return false;
  cpu_set_t cpuset;
  CPU_ZERO(&cpuset);
  CPU_SET(static_cast<std::size_t>(core_id), &cpuset);
  return pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) == 0;
#else
  (void)core_id;
  return false;
#endif
}

}  // namespace lob
