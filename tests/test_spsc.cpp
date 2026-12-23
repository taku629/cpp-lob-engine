#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

#include "lob/baseline_book.hpp"
#include "lob/pool_book.hpp"
#include "lob/spsc_queue.hpp"
#include "lob/wire_protocol.hpp"
#include "lob/workload.hpp"

#define CHECK(cond)                                                                         \
  do {                                                                                      \
    if (!(cond)) {                                                                          \
      std::cerr << "SPSC CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond     \
                << "\n";                                                                    \
      std::exit(1);                                                                         \
    }                                                                                       \
  } while (0)

int main() {
  // 1. Sequence integrity test across 2,000,000 messages (single-item push/pop).
  {
    constexpr std::uint64_t kCount = 2'000'000;
    lob::SpscQueue<std::uint64_t> q(1 << 12);

    std::thread consumer([&]() {
      std::uint64_t expected = 0;
      std::uint64_t val = 0;
      while (expected < kCount) {
        if (q.try_pop(val)) {
          CHECK(val == expected);
          ++expected;
        }
      }
    });

    for (std::uint64_t i = 0; i < kCount; ++i) {
      while (!q.try_push(i)) {
      }
    }
    consumer.join();
    std::cout << "[SPSC 1] 2M single-item lock-free ordering test PASSED\n";
  }

  // 2. Batched consumer pop integrity test.
  {
    constexpr std::uint64_t kCount = 1'000'000;
    lob::SpscQueue<std::uint64_t> q(1 << 11);

    std::thread consumer([&]() {
      std::array<std::uint64_t, 64> batch{};
      std::uint64_t expected = 0;
      while (expected < kCount) {
        const std::size_t n = q.try_pop_batch(batch.data(), batch.size());
        for (std::size_t i = 0; i < n; ++i) {
          CHECK(batch[i] == expected);
          ++expected;
        }
      }
    });

    for (std::uint64_t i = 0; i < kCount; ++i) {
      while (!q.try_push(i)) {
      }
    }
    consumer.join();
    std::cout << "[SPSC 2] 1M batched pop ordering test PASSED\n";
  }

  // 3. End-to-end 2-thread WireMessage -> SPSC -> PoolBook vs single-threaded BaselineBook.
  {
    lob::WorkloadConfig cfg{};
    cfg.num_events = 200'000;
    cfg.seed_orders = 1'000;
    cfg.seed = 4242;
    const auto reqs = lob::generate_realistic_workload(cfg);

    // Reference single-threaded baseline
    lob::BaselineBook ref_book({cfg.min_price, cfg.max_price, 1'000'000});
    lob::CountingTradeSink ref_sink{};
    for (const auto& r : reqs) {
      (void)ref_book.process(r, ref_sink);
    }

    // 2-thread SPSC + PoolBook
    lob::SpscQueue<lob::WireMessage> q(1 << 14);
    lob::PoolBook pool_book({cfg.min_price, cfg.max_price, 1'000'000});
    lob::CountingTradeSink pool_sink{};

    std::thread consumer([&]() {
      lob::WireMessage msg{};
      while (true) {
        if (!q.try_pop(msg)) continue;
        if ((msg.flags & lob::kFlagEndOfStream) != 0) break;
        (void)pool_book.process(lob::decode_wire(msg), pool_sink);
      }
    });

    for (std::size_t i = 0; i < reqs.size(); ++i) {
      const lob::WireMessage m = lob::encode_wire(reqs[i], static_cast<lob::SeqNum>(i + 1));
      while (!q.try_push(m)) {
      }
    }
    lob::WireMessage eos{};
    eos.flags = lob::kFlagEndOfStream;
    while (!q.try_push(eos)) {
    }
    consumer.join();

    CHECK(pool_book.verify_invariants());
    CHECK(pool_book.book_checksum() == ref_book.book_checksum());
    CHECK(pool_sink.count == ref_sink.count);
    CHECK(pool_sink.hash_state == ref_sink.hash_state);
    std::cout << "[SPSC 3] 200k end-to-end 2-thread pipeline bit-identical PASSED\n";
  }

  return 0;
}
