#include <cmath>
#include <cstdlib>
#include <iostream>
#include <random>
#include <vector>

#include "lob/baseline_book.hpp"
#include "lob/itch50.hpp"
#include "lob/pool_book.hpp"
#include "lob/signals.hpp"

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

}  // namespace

int main() {
  test_stp_modes<lob::BaselineBook>("BaselineBook");
  test_stp_modes<lob::PoolBook>("PoolBook");
  test_stp_differential_fuzz();
  test_itch50_replay_and_diff();
  test_microstructure_signals();
  std::cout << "ALL STP, ITCH 5.0, AND MICROSTRUCTURE TESTS PASSED!\n";
  return 0;
}
