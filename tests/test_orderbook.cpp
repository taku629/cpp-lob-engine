#include <cassert>
#include <iostream>
#include <random>
#include <unordered_map>
#include <vector>

#include "lob/baseline_book.hpp"
#include "lob/flat_order_map.hpp"
#include "lob/hierarchical_bitmap.hpp"
#include "lob/pool_book.hpp"

#define CHECK(cond)                                                                         \
  do {                                                                                      \
    if (!(cond)) {                                                                          \
      std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond << "\n"; \
      std::exit(1);                                                                         \
    }                                                                                       \
  } while (0)

namespace {

template <typename Book>
void run_book_suite(const char* name) {
  std::cout << "Running unit suite for " << name << "...\n";

  // 1. FIFO price-time priority & partial fills
  {
    Book book({100, 200, 1000});
    lob::VectorTradeSink sink;

    auto r1 = book.add_order({1, 10, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink);
    auto r2 = book.add_order({2, 11, 150, 20, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink);
    auto r3 = book.add_order({3, 12, 151, 15, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink);
    CHECK(r1.accepted && r2.accepted && r3.accepted);
    CHECK(sink.trades.empty());
    CHECK(book.top_of_book().best_ask == 150);
    CHECK(book.top_of_book().best_ask_qty == 30);

    // Sweep across 150 (all 30) and 5 from 151
    auto r4 = book.add_order({4, 20, 152, 35, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink);
    CHECK(r4.accepted && r4.filled_qty == 35 && r4.remaining_qty == 0 && r4.trade_count == 3);
    CHECK(sink.trades.size() == 3);
    CHECK(sink.trades[0].maker_order_id == 10 && sink.trades[0].price == 150 && sink.trades[0].qty == 10);
    CHECK(sink.trades[1].maker_order_id == 11 && sink.trades[1].price == 150 && sink.trades[1].qty == 20);
    CHECK(sink.trades[2].maker_order_id == 12 && sink.trades[2].price == 151 && sink.trades[2].qty == 5);
    CHECK(book.top_of_book().best_ask == 151 && book.top_of_book().best_ask_qty == 10);
    CHECK(book.active_order_count() == 1);
  }

  // 2. PostOnly semantics
  {
    Book book({100, 200, 1000});
    lob::VectorTradeSink sink;
    CHECK(book.add_order({1, 1, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).accepted);

    // Buy PostOnly at 150 would cross -> reject
    auto r_bad = book.add_order({2, 2, 150, 5, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::PostOnly, lob::StpMode::None, lob::kNoTraderId}, sink);
    CHECK(!r_bad.accepted && r_bad.reject == lob::RejectReason::PostOnlyWouldCross);
    CHECK(sink.trades.empty());

    // Buy PostOnly at 149 rests cleanly
    auto r_ok = book.add_order({3, 3, 149, 5, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::PostOnly, lob::StpMode::None, lob::kNoTraderId}, sink);
    CHECK(r_ok.accepted && r_ok.remaining_qty == 5);
    CHECK(book.top_of_book().best_bid == 149);
  }

  // 3. FOK atomic all-or-nothing
  {
    Book book({100, 200, 1000});
    lob::VectorTradeSink sink;
    CHECK(book.add_order({1, 1, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).accepted);
    CHECK(book.add_order({2, 2, 151, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).accepted);
    const auto before_hash = book.book_checksum();

    // Needs 25 at <=151, only 20 available -> MUST NOT mutate book
    auto r_fail = book.add_order({3, 3, 151, 25, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::FOK, lob::StpMode::None, lob::kNoTraderId}, sink);
    CHECK(!r_fail.accepted && r_fail.reject == lob::RejectReason::FokInsufficientQty);
    CHECK(sink.trades.empty());
    CHECK(book.book_checksum() == before_hash);

    // Needs 20 at <=151 -> succeeds completely
    auto r_ok = book.add_order({4, 4, 151, 20, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::FOK, lob::StpMode::None, lob::kNoTraderId}, sink);
    CHECK(r_ok.accepted && r_ok.filled_qty == 20 && r_ok.remaining_qty == 0);
    CHECK(book.active_order_count() == 0);
  }

  // 4. IOC & Market orders never rest
  {
    Book book({100, 200, 1000});
    lob::VectorTradeSink sink;
    CHECK(book.add_order({1, 1, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).accepted);
    auto r_ioc = book.add_order({2, 2, 150, 25, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::IOC, lob::StpMode::None, lob::kNoTraderId}, sink);
    CHECK(r_ioc.accepted && r_ioc.filled_qty == 10 && r_ioc.remaining_qty == 0);
    CHECK(book.active_order_count() == 0);

    CHECK(book.add_order({3, 3, 140, 8, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).accepted);
    auto r_mkt = book.add_order({4, 4, 0, 20, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::Market, lob::StpMode::None, lob::kNoTraderId}, sink);
    CHECK(r_mkt.accepted && r_mkt.filled_qty == 8 && r_mkt.remaining_qty == 0);
    CHECK(book.active_order_count() == 0);
  }

  // 5. Modify: size-down preserves FIFO priority; size-up loses FIFO priority
  {
    Book book({100, 200, 1000});
    lob::VectorTradeSink sink;
    CHECK(book.add_order({1, 100, 150, 20, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).accepted);
    CHECK(book.add_order({2, 101, 150, 20, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).accepted);

    // Reduce order 100 from 20 -> 12: MUST keep queue priority ahead of 101
    auto m1 = book.modify_order(100, 150, 12, 3, sink);
    CHECK(m1.accepted && m1.remaining_qty == 12);
    CHECK(book.top_of_book().best_bid_qty == 32);

    // Aggressive sell of 10 must fill order 100, NOT 101
    auto s1 = book.add_order({4, 200, 150, 10, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::IOC, lob::StpMode::None, lob::kNoTraderId}, sink);
    CHECK(s1.filled_qty == 10 && sink.trades.back().maker_order_id == 100);

    // Now size-up order 100 from 2 -> 15: MUST lose priority behind 101
    auto m2 = book.modify_order(100, 150, 15, 5, sink);
    CHECK(m2.accepted && m2.remaining_qty == 15);
    auto s2 = book.add_order({6, 201, 150, 5, lob::ActionType::Add, lob::Side::Sell, lob::OrderType::IOC, lob::StpMode::None, lob::kNoTraderId}, sink);
    CHECK(s2.filled_qty == 5 && sink.trades.back().maker_order_id == 101);
  }

  // 6. Cancel head / middle / tail & error handling
  {
    Book book({100, 200, 1000});
    lob::VectorTradeSink sink;
    CHECK(book.add_order({1, 1, 150, 10, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).accepted);
    CHECK(book.add_order({2, 2, 150, 20, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).accepted);
    CHECK(book.add_order({3, 3, 150, 30, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).accepted);

    // Duplicate ID rejected
    CHECK(book.add_order({4, 2, 150, 5, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).reject ==
          lob::RejectReason::DuplicateOrderId);
    // Out of range price rejected
    CHECK(book.add_order({5, 9, 250, 5, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).reject ==
          lob::RejectReason::PriceOutOfRange);
    // Zero qty rejected
    CHECK(book.add_order({6, 9, 150, 0, lob::ActionType::Add, lob::Side::Buy, lob::OrderType::Limit, lob::StpMode::None, lob::kNoTraderId}, sink).reject ==
          lob::RejectReason::InvalidQuantity);

    CHECK(book.cancel_order(2).accepted);  // middle
    CHECK(book.cancel_order(1).accepted);  // head
    CHECK(book.cancel_order(3).accepted);  // tail
    CHECK(!book.cancel_order(3).accepted); // double cancel
    CHECK(book.active_order_count() == 0);
    CHECK(!book.top_of_book().has_bid());
  }
}

void test_hierarchical_bitmap_boundaries() {
  std::cout << "Running HierarchicalBitmap boundary tests...\n";
  constexpr std::size_t kN = 65536;
  lob::HierarchicalBitmap bm(kN);
  std::vector<bool> ref(kN, false);

  std::vector<std::size_t> probes = {0, 1, 63, 64, 65, 4095, 4096, 4097, 32767, 32768, 65534, 65535};
  for (std::size_t p : probes) {
    bm.set(p);
    ref[p] = true;
  }
  CHECK(bm.find_first() == 0);
  CHECK(bm.find_last() == 65535);

  // Forward scan matches probes exactly
  std::vector<std::size_t> fwd;
  for (std::size_t cur = bm.find_first(); cur != lob::HierarchicalBitmap::kNone; cur = bm.find_next(cur)) {
    fwd.push_back(cur);
  }
  CHECK(fwd == probes);

  // Backward scan matches reversed probes exactly
  std::vector<std::size_t> bwd;
  for (std::size_t cur = bm.find_last(); cur != lob::HierarchicalBitmap::kNone; cur = bm.find_prev(cur)) {
    bwd.push_back(cur);
  }
  std::reverse(bwd.begin(), bwd.end());
  CHECK(bwd == probes);

  // Random toggle stress
  std::mt19937_64 rng(12345);
  for (int iter = 0; iter < 5000; ++iter) {
    std::size_t idx = rng() % kN;
    if (ref[idx]) {
      bm.clear(idx);
      ref[idx] = false;
    } else {
      bm.set(idx);
      ref[idx] = true;
    }
    if ((iter & 63) == 0) {
      std::size_t ref_first = lob::HierarchicalBitmap::kNone;
      std::size_t ref_last = lob::HierarchicalBitmap::kNone;
      for (std::size_t i = 0; i < kN; ++i) {
        if (ref[i]) {
          if (ref_first == lob::HierarchicalBitmap::kNone) ref_first = i;
          ref_last = i;
        }
      }
      CHECK(bm.find_first() == ref_first);
      CHECK(bm.find_last() == ref_last);
    }
  }
}

void test_flat_order_map_stress() {
  std::cout << "Running FlatOrderMap backward-shift stress tests...\n";
  lob::FlatOrderMap fmap(1024);
  std::unordered_map<lob::OrderId, std::uint32_t> ref;
  std::mt19937_64 rng(777);

  for (int step = 0; step < 100'000; ++step) {
    const lob::OrderId key = 1 + (rng() % 2000);
    if ((rng() & 1U) == 0U) {
      if (ref.size() < 900 && ref.find(key) == ref.end()) {
        const std::uint32_t val = static_cast<std::uint32_t>(step);
        CHECK(fmap.insert(key, val));
        ref.emplace(key, val);
      }
    } else {
      auto it = ref.find(key);
      const std::uint32_t erased = fmap.erase(key);
      if (it == ref.end()) {
        CHECK(erased == lob::FlatOrderMap::kNotFound);
      } else {
        CHECK(erased == it->second);
        ref.erase(it);
      }
    }
    if ((step & 1023) == 0) {
      CHECK(fmap.size() == ref.size());
      for (const auto& [k, v] : ref) {
        CHECK(fmap.find(k) == v);
      }
    }
  }
}

}  // namespace

int main() {
  test_hierarchical_bitmap_boundaries();
  test_flat_order_map_stress();
  run_book_suite<lob::BaselineBook>("BaselineBook");
  run_book_suite<lob::PoolBook>("PoolBook");
  std::cout << "ALL UNIT TESTS PASSED!\n";
  return 0;
}
