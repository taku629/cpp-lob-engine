#include <cstdlib>
#include <iostream>
#include <vector>

#include "lob/baseline_book.hpp"
#include "lob/pool_book.hpp"
#include "lob/workload.hpp"

#define CHECK(cond)                                                                         \
  do {                                                                                      \
    if (!(cond)) {                                                                          \
      std::cerr << "DIFF CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond     \
                << "\n";                                                                    \
      std::exit(1);                                                                         \
    }                                                                                       \
  } while (0)

int main() {
  // Phase 1: Dense invariant check on 50,000 mixed events (verifies every single step).
  {
    lob::WorkloadConfig cfg{};
    cfg.num_events = 50'000;
    cfg.seed_orders = 400;
    cfg.min_price = 98'000;
    cfg.max_price = 102'000;
    cfg.seed = 2026;
    const auto events = lob::generate_realistic_workload(cfg);

    lob::BaselineBook baseline({cfg.min_price, cfg.max_price, 200'000});
    lob::PoolBook pool({cfg.min_price, cfg.max_price, 200'000});

    lob::VectorTradeSink base_trades;
    lob::VectorTradeSink pool_trades;

    for (std::size_t i = 0; i < events.size(); ++i) {
      base_trades.clear();
      pool_trades.clear();

      const auto rb = baseline.process(events[i], base_trades);
      const auto rp = pool.process(events[i], pool_trades);

      CHECK(rb.accepted == rp.accepted);
      CHECK(rb.reject == rp.reject);
      CHECK(rb.filled_qty == rp.filled_qty);
      CHECK(rb.remaining_qty == rp.remaining_qty);
      CHECK(rb.trade_count == rp.trade_count);
      CHECK(base_trades.trades.size() == pool_trades.trades.size());
      for (std::size_t t = 0; t < base_trades.trades.size(); ++t) {
        const auto& tb = base_trades.trades[t];
        const auto& tp = pool_trades.trades[t];
        CHECK(tb.maker_order_id == tp.maker_order_id);
        CHECK(tb.taker_order_id == tp.taker_order_id);
        CHECK(tb.price == tp.price);
        CHECK(tb.qty == tp.qty);
        CHECK(tb.aggressor_side == tp.aggressor_side);
      }

      const auto tob_b = baseline.top_of_book();
      const auto tob_p = pool.top_of_book();
      CHECK(tob_b.best_bid == tob_p.best_bid);
      CHECK(tob_b.best_bid_qty == tob_p.best_bid_qty);
      CHECK(tob_b.best_ask == tob_p.best_ask);
      CHECK(tob_b.best_ask_qty == tob_p.best_ask_qty);
      CHECK(baseline.active_order_count() == pool.active_order_count());

      if ((i & 255U) == 0U) {
        CHECK(pool.verify_invariants());
        CHECK(baseline.book_checksum() == pool.book_checksum());
      }
    }
    CHECK(pool.verify_invariants());
    CHECK(baseline.book_checksum() == pool.book_checksum());
    std::cout << "[Phase 1] 50k dense differential + invariant check PASSED (checksum=0x"
              << std::hex << pool.book_checksum() << std::dec << ")\n";
  }

  // Phase 2: 500,000-event high-volume differential fuzzing.
  {
    lob::WorkloadConfig cfg{};
    cfg.num_events = 500'000;
    cfg.seed_orders = 2'000;
    cfg.min_price = 90'000;
    cfg.max_price = 110'000;
    cfg.seed = 99991;
    const auto events = lob::generate_realistic_workload(cfg);

    lob::BaselineBook baseline({cfg.min_price, cfg.max_price, 1'000'000});
    lob::PoolBook pool({cfg.min_price, cfg.max_price, 1'000'000});

    lob::CountingTradeSink base_sink;
    lob::CountingTradeSink pool_sink;

    for (std::size_t i = 0; i < events.size(); ++i) {
      const auto rb = baseline.process(events[i], base_sink);
      const auto rp = pool.process(events[i], pool_sink);
      CHECK(rb.accepted == rp.accepted);
      CHECK(rb.reject == rp.reject);
      CHECK(rb.filled_qty == rp.filled_qty);
      CHECK(rb.remaining_qty == rp.remaining_qty);
      CHECK(rb.trade_count == rp.trade_count);
    }

    CHECK(base_sink.count == pool_sink.count);
    CHECK(base_sink.total_qty == pool_sink.total_qty);
    CHECK(base_sink.hash_state == pool_sink.hash_state);
    CHECK(pool.verify_invariants());
    CHECK(baseline.book_checksum() == pool.book_checksum());
    std::cout << "[Phase 2] 500k differential fuzzing PASSED (trades=" << pool_sink.count
              << ", checksum=0x" << std::hex << pool.book_checksum() << std::dec << ")\n";
  }

  return 0;
}
