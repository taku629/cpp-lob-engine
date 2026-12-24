#include <cmath>
#include <cstdlib>
#include <iostream>
#include <random>
#include <vector>

#include "lob/baseline_book.hpp"
#include "lob/itch50.hpp"
#include "lob/md_feed.hpp"
#include "lob/pool_book.hpp"
#include "lob/signals.hpp"
#include "lob/workload.hpp"

#define CHECK(cond)                                                                         \
  do {                                                                                      \
    if (!(cond)) {                                                                          \
      std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond << "\n"; \
      std::exit(1);                                                                         \
    }                                                                                       \
  } while (0)

namespace {

template <typename Book>
void test_stp_modes(const char* name) {
  std::cout << "Running STP suite for " << name << "...\n";

  // 1. CancelNewest: stops matching at self-order, does not rest remainder
  {
    Book book({100, 200, 1000});
    lob::VectorTradeSink sink;
    CHECK(book.add_order({1, 1, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, 42}, sink).accepted);
    CHECK(book.add_order({2, 2, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, 99}, sink).accepted);

    auto r = book.add_order({3, 3, 150, 15, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::CancelNewest, 42}, sink);
    CHECK(r.accepted && r.filled_qty == 0 && r.remaining_qty == 0);
    CHECK(r.stp_cancels == 1 && r.reject == lob::RejectReason::SelfTradePrevented);
    CHECK(sink.trades.empty());
    CHECK(book.active_order_count() == 2);  // Both resting asks untouched
  }

  // 2. CancelOldest: cancels own resting order and matches next trader's order
  {
    Book book({100, 200, 1000});
    lob::VectorTradeSink sink;
    CHECK(book.add_order({1, 1, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, 42}, sink).accepted);
    CHECK(book.add_order({2, 2, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, 99}, sink).accepted);

    auto r = book.add_order({3, 3, 150, 15, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::CancelOldest, 42}, sink);
    CHECK(r.accepted && r.filled_qty == 10 && r.remaining_qty == 5 && r.stp_cancels == 1);
    CHECK(sink.trades.size() == 1 && sink.trades[0].maker_order_id == 2);
    CHECK(book.top_of_book().best_bid == 150 && book.top_of_book().best_bid_qty == 5);
    CHECK(!book.top_of_book().has_ask());
  }

  // 3. CancelBoth: cancels own resting order AND incoming order
  {
    Book book({100, 200, 1000});
    lob::VectorTradeSink sink;
    CHECK(book.add_order({1, 1, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, 42}, sink).accepted);
    CHECK(book.add_order({2, 2, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, 99}, sink).accepted);

    auto r = book.add_order({3, 3, 150, 15, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::CancelBoth, 42}, sink);
    CHECK(r.accepted && r.filled_qty == 0 && r.remaining_qty == 0 && r.stp_cancels == 2);
    CHECK(r.reject == lob::RejectReason::SelfTradePrevented);
    CHECK(book.active_order_count() == 1 && book.top_of_book().best_ask_qty == 10);
  }

  // 4. FOK + STP interaction (must reject atomically without mutating book)
  {
    Book book({100, 200, 1000});
    lob::VectorTradeSink sink;
    CHECK(book.add_order({1, 1, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, 42}, sink).accepted);
    CHECK(book.add_order({2, 2, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, 99}, sink).accepted);
    const auto h0 = book.book_checksum();

    // Needs 15, only 10 from non-self trader 99 -> FOK rejected atomically
    auto r = book.add_order({3, 3, 150, 15, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::FOK, lob::StpMode::CancelOldest, 42}, sink);
    CHECK(!r.accepted && r.reject == lob::RejectReason::FokInsufficientQty);
    CHECK(book.book_checksum() == h0);
  }
}

void test_stp_differential_fuzz() {
  std::cout << "Running 100k STP differential fuzzing (BaselineBook vs PoolBook)...\n";
  lob::BaselineBook base({9900, 10100, 100'000});
  lob::PoolBook pool({9900, 10100, 100'000});
  lob::CountingTradeSink sb{}, sp{};

  std::mt19937_64 rng(8888);
  std::vector<lob::OrderId> live;
  lob::OrderId next_id = 1;

  for (int i = 0; i < 100'000; ++i) {
    lob::OrderRequest req{};
    req.timestamp = static_cast<lob::Timestamp>(i * 100);
    req.trader_id = static_cast<lob::TraderId>(1 + (rng() % 4));  // High self-trade collision rate!
    req.stp_mode = static_cast<lob::StpMode>(rng() % 4);

    const std::uint64_t r = rng() % 100;
    if (r < 35 && !live.empty()) {
      const std::size_t idx = rng() % live.size();
      req.action = lob::ActionType::Cancel;
      req.order_id = live[idx];
      live[idx] = live.back();
      live.pop_back();
    } else if (r < 50 && !live.empty()) {
      req.action = lob::ActionType::Modify;
      req.order_id = live[rng() % live.size()];
      req.price = 9985 + static_cast<lob::Price>(rng() % 31);
      req.qty = 1 + (rng() % 20);
    } else {
      req.action = lob::ActionType::Add;
      req.order_id = next_id++;
      req.side = (rng() & 1U) == 0U ? lob::Side::Buy : lob::Side::Sell;
      req.price = 9985 + static_cast<lob::Price>(rng() % 31);
      req.qty = 1 + (rng() % 25);
      req.type = static_cast<lob::OrderType>(rng() % 5);
      if (req.type == lob::OrderType::Limit || req.type == lob::OrderType::PostOnly) {
        live.push_back(req.order_id);
      }
    }

    const auto rb = base.process(req, sb);
    const auto rp = pool.process(req, sp);
    CHECK(rb.accepted == rp.accepted);
    CHECK(rb.reject == rp.reject);
    CHECK(rb.filled_qty == rp.filled_qty);
    CHECK(rb.remaining_qty == rp.remaining_qty);
    CHECK(rb.trade_count == rp.trade_count);
    CHECK(rb.stp_cancels == rp.stp_cancels);
  }
  CHECK(sb.count == sp.count && sb.hash_state == sp.hash_state);
  CHECK(pool.verify_invariants());
  CHECK(base.book_checksum() == pool.book_checksum());
  std::cout << "  PASSED (trades=" << sp.count << ", checksum=0x" << std::hex
            << pool.book_checksum() << std::dec << ")\n";
}

void test_itch50_replay_and_diff() {
  std::cout << "Running NASDAQ ITCH 5.0 binary parser & differential replay test...\n";
  const auto stream = lob::itch50::generate_sample_itch_stream(100'000, 1, 5050);

  lob::BaselineBook base({10'000, 30'000, 200'000});
  lob::PoolBook pool({10'000, 30'000, 200'000});

  const auto st_b = lob::itch50::replay_stream(stream, base, 1, 100);
  const auto st_p = lob::itch50::replay_stream(stream, pool, 1, 100);

  CHECK(st_b.total_msgs == st_p.total_msgs);
  CHECK(st_p.add_msgs > 40'000 && st_p.delete_msgs > 20'000 && st_p.replace_msgs > 5'000 &&
        st_p.exec_msgs > 3'000 && st_p.cancel_msgs > 3'000);
  CHECK(pool.verify_invariants());
  CHECK(base.book_checksum() == pool.book_checksum());
  std::cout << "  PASSED (" << st_p.total_msgs << " ITCH msgs, " << (stream.size() / 1024)
            << " KiB, checksum=0x" << std::hex << pool.book_checksum() << std::dec << ")\n";
}

void test_microstructure_signals() {
  std::cout << "Running inline microstructure signal tests...\n";
  lob::PoolBook book({100, 200, 1000});
  lob::RollingTfiSink<4> tfi;

  // Bid 150 qty 30, Bid 149 qty 20; Ask 152 qty 10, Ask 153 qty 40
  CHECK(book.add_order({1, 1, 150, 30, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit}, tfi).accepted);
  CHECK(book.add_order({2, 2, 149, 20, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit}, tfi).accepted);
  CHECK(book.add_order({3, 3, 152, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit}, tfi).accepted);
  CHECK(book.add_order({4, 4, 153, 40, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit}, tfi).accepted);

  const auto snap = lob::compute_microstructure(book);
  CHECK(snap.valid);
  CHECK(std::abs(snap.mid_price - 151.0) < 1e-12);
  CHECK(std::abs(snap.spread - 2.0) < 1e-12);
  // L1 OBI = (30 - 10) / (30 + 10) = +0.5
  CHECK(std::abs(snap.l1_obi - 0.5) < 1e-12);
  // Micro-price = (150*10 + 152*30) / 40 = 6060 / 40 = 151.5
  CHECK(std::abs(snap.micro_price - 151.5) < 1e-12);
  // L5 weighted: wb = 30/1 + 20/2 = 40; wa = 10/1 + 40/2 = 30 -> (40-30)/70 = 1/7
  CHECK(std::abs(snap.l5_obi - (10.0 / 70.0)) < 1e-12);

  // Aggressive buy of 10 -> TFI = +1.0
  CHECK(book.add_order({5, 5, 152, 10, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::IOC}, tfi).filled_qty == 10);
  CHECK(std::abs(tfi.tfi() - 1.0) < 1e-12);
  // Aggressive sell of 30 -> buy=10, sell=30 -> TFI = -0.5
  CHECK(book.add_order({6, 6, 150, 30, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::IOC}, tfi).filled_qty == 30);
  CHECK(std::abs(tfi.tfi() - (-0.5)) < 1e-12);
  std::cout << "  PASSED\n";
}

template <typename Book>
void test_iceberg_semantics(const char* name) {
  std::cout << "Running Iceberg semantics suite for " << name << "...\n";
  Book book({100, 200, 1000});
  lob::VectorTradeSink sink;

  // Order 1: Iceberg Sell 35 @ 150, peak = 10 (displays 10, hides 25)
  lob::OrderRequest ice{};
  ice.timestamp = 1;
  ice.order_id = 1;
  ice.price = 150;
  ice.qty = 35;
  ice.action = lob::ActionType::Add;
  ice.side = lob::Side::Sell;
  ice.type = lob::OrderType::Limit;
  ice.peak_qty = 10;
  CHECK(book.add_order(ice, sink).accepted);
  // Visible L2 must show ONLY 10, not 35!
  CHECK(book.top_of_book().best_ask == 150 && book.top_of_book().best_ask_qty == 10);

  // Order 2: Normal Sell 12 @ 150 behind Iceberg
  CHECK(book.add_order({2, 2, 150, 12, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit}, sink).accepted);
  CHECK(book.top_of_book().best_ask_qty == 22);

  // Sweep 25 @ 150:
  //   1) Fill 10 from Iceberg #1 (visible tip exhausted -> replenishes 10 & moves BEHIND #2!)
  //   2) Fill 12 from Normal #2 (now at head of FIFO!)
  //   3) Fill 3 from Iceberg #1's replenished clip (leaves 7 visible + 15 hidden)
  auto r = book.add_order({3, 10, 150, 25, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::IOC}, sink);
  CHECK(r.accepted && r.filled_qty == 25 && r.trade_count == 3);
  CHECK(sink.trades[0].maker_order_id == 1 && sink.trades[0].qty == 10);
  CHECK(sink.trades[1].maker_order_id == 2 && sink.trades[1].qty == 12);
  CHECK(sink.trades[2].maker_order_id == 1 && sink.trades[2].qty == 3);
  CHECK(book.top_of_book().best_ask_qty == 7);

  // FOK for 22 @ 150 must SUCCEED because 7 visible + 15 hidden = 22 matchable!
  auto fok = book.add_order({4, 11, 150, 22, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::FOK}, sink);
  CHECK(fok.accepted && fok.filled_qty == 22);
  CHECK(book.active_order_count() == 0);
}

void test_iceberg_differential_fuzz() {
  std::cout << "Running 100k Iceberg + STP differential fuzzing...\n";
  lob::BaselineBook base({9950, 10050, 100'000});
  lob::PoolBook pool({9950, 10050, 100'000});
  lob::CountingTradeSink sb{}, sp{};

  std::mt19937_64 rng(20261224);
  std::vector<lob::OrderId> live;
  lob::OrderId next_id = 1;

  for (int i = 0; i < 100'000; ++i) {
    lob::OrderRequest req{};
    req.timestamp = static_cast<lob::Timestamp>(i * 100);
    req.trader_id = static_cast<lob::TraderId>(1 + (rng() % 5));
    req.stp_mode = static_cast<lob::StpMode>(rng() % 4);
    const std::uint64_t r = rng() % 100;
    if (r < 30 && !live.empty()) {
      const std::size_t idx = rng() % live.size();
      req.action = lob::ActionType::Cancel;
      req.order_id = live[idx];
      live[idx] = live.back();
      live.pop_back();
    } else if (r < 45 && !live.empty()) {
      req.action = lob::ActionType::Modify;
      req.order_id = live[rng() % live.size()];
      req.price = 9990 + static_cast<lob::Price>(rng() % 21);
      req.qty = 1 + (rng() % 50);
    } else {
      req.action = lob::ActionType::Add;
      req.order_id = next_id++;
      req.side = (rng() & 1U) == 0U ? lob::Side::Buy : lob::Side::Sell;
      req.price = 9990 + static_cast<lob::Price>(rng() % 21);
      req.qty = 5 + (rng() % 60);
      req.type = static_cast<lob::OrderType>(rng() % 5);
      // 35% of Limit/PostOnly orders are Icebergs with peak in [3..15]
      if ((req.type == lob::OrderType::Limit || req.type == lob::OrderType::PostOnly) &&
          (rng() % 100) < 35) {
        req.peak_qty = 3 + (rng() % 13);
      }
      if (req.type == lob::OrderType::Limit || req.type == lob::OrderType::PostOnly) {
        live.push_back(req.order_id);
      }
    }

    const auto rb = base.process(req, sb);
    const auto rp = pool.process(req, sp);
    CHECK(rb.accepted == rp.accepted && rb.reject == rp.reject);
    CHECK(rb.filled_qty == rp.filled_qty && rb.remaining_qty == rp.remaining_qty);
    CHECK(rb.trade_count == rp.trade_count && rb.stp_cancels == rp.stp_cancels);
  }
  CHECK(sb.count == sp.count && sb.hash_state == sp.hash_state);
  CHECK(pool.verify_invariants());
  CHECK(base.book_checksum() == pool.book_checksum());
  std::cout << "  PASSED (trades=" << sp.count << ", checksum=0x" << std::hex
            << pool.book_checksum() << std::dec << ")\n";
}

void test_l2_incremental_feed_parity() {
  std::cout << "Running L2 incremental market-data feed parity test (50k events)...\n";
  lob::WorkloadConfig cfg{};
  cfg.num_events = 50'000;
  cfg.seed_orders = 300;
  cfg.min_price = 99'500;
  cfg.max_price = 100'500;
  cfg.seed = 31415;
  const auto events = lob::generate_realistic_workload(cfg);

  lob::PoolBook book({cfg.min_price, cfg.max_price, 100'000});
  lob::L2FeedPublisher<lob::PoolBook, 32> pub(book);
  lob::ShadowL2Book shadow;
  lob::NullTradeSink null_trades;

  for (std::size_t i = 0; i < events.size(); ++i) {
    (void)pub.process_and_publish(events[i], null_trades,
                                  [&](const lob::L2Delta& d) { shadow.apply(d); });
    if ((i & 511U) == 0U || i + 1 == events.size()) {
      const auto live_bids = book.depth(lob::Side::Buy, 32);
      const auto shad_bids = shadow.depth(lob::Side::Buy, 32);
      const auto live_asks = book.depth(lob::Side::Sell, 32);
      const auto shad_asks = shadow.depth(lob::Side::Sell, 32);
      CHECK(live_bids.size() == shad_bids.size());
      CHECK(live_asks.size() == shad_asks.size());
      for (std::size_t k = 0; k < live_bids.size(); ++k) {
        CHECK(live_bids[k].price == shad_bids[k].price &&
              live_bids[k].total_qty == shad_bids[k].total_qty &&
              live_bids[k].order_count == shad_bids[k].order_count);
      }
      for (std::size_t k = 0; k < live_asks.size(); ++k) {
        CHECK(live_asks[k].price == shad_asks[k].price &&
              live_asks[k].total_qty == shad_asks[k].total_qty &&
              live_asks[k].order_count == shad_asks[k].order_count);
      }
    }
  }
  std::cout << "  PASSED (" << shadow.delta_count()
            << " incremental L2 deltas applied, 100% top-32 parity)\n";
}

}  // namespace

int main() {
  test_stp_modes<lob::BaselineBook>("BaselineBook");
  test_stp_modes<lob::PoolBook>("PoolBook");
  test_stp_differential_fuzz();
  test_itch50_replay_and_diff();
  test_microstructure_signals();
  test_iceberg_semantics<lob::BaselineBook>("BaselineBook");
  test_iceberg_semantics<lob::PoolBook>("PoolBook");
  test_iceberg_differential_fuzz();
  test_l2_incremental_feed_parity();
  std::cout << "ALL STP, ITCH 5.0, ICEBERG, L2 FEED, AND MICROSTRUCTURE TESTS PASSED!\n";
  return 0;
}
