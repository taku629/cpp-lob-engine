#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "lob/baseline_book.hpp"
#include "lob/pool_book.hpp"
#include "lob/spsc_queue.hpp"
#include "lob/wire_protocol.hpp"
#include "lob/workload.hpp"

namespace {

void print_usage() {
  std::cout << "Usage:\n"
            << "  lob_replay generate <tape_path> [num_events=500000]\n"
            << "  lob_replay replay   <tape_path> [engine=pool|baseline|spsc|verify]\n";
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    print_usage();
    return 1;
  }

  const std::string mode = argv[1];
  const std::string path = argv[2];

  if (mode == "generate") {
    lob::WorkloadConfig cfg{};
    if (argc >= 4) {
      cfg.num_events = std::stoull(argv[3]);
    }
    const auto reqs = lob::generate_realistic_workload(cfg);
    lob::write_tape(path, cfg.min_price, cfg.max_price, reqs);
    std::cout << "Generated binary L3 tape: " << path << " (" << reqs.size() << " events, "
              << (reqs.size() * sizeof(lob::WireMessage) / (1024 * 1024)) << " MB)\n";
    return 0;
  }

  if (mode == "replay") {
    const std::string engine = (argc >= 4) ? argv[3] : "verify";
    const auto tape = lob::read_tape(path);
    const std::size_t n = tape.messages.size();
    std::cout << "Loaded tape: " << n << " wire messages (ticks [" << tape.header.min_price
              << ", " << tape.header.max_price << "])\n";

    auto run_pool = [&]() {
      lob::PoolBook book({tape.header.min_price, tape.header.max_price, 1'000'000});
      lob::CountingTradeSink sink{};
      const auto t0 = std::chrono::steady_clock::now();
      for (const auto& m : tape.messages) {
        (void)book.process(lob::decode_wire(m), sink);
      }
      const auto t1 = std::chrono::steady_clock::now();
      const double sec = std::chrono::duration<double>(t1 - t0).count();
      return std::tuple{sec, book.book_checksum(), sink.count, sink.hash_state, book.top_of_book(),
                        book.active_order_count()};
    };

    auto run_baseline = [&]() {
      lob::BaselineBook book({tape.header.min_price, tape.header.max_price, 1'000'000});
      lob::CountingTradeSink sink{};
      const auto t0 = std::chrono::steady_clock::now();
      for (const auto& m : tape.messages) {
        (void)book.process(lob::decode_wire(m), sink);
      }
      const auto t1 = std::chrono::steady_clock::now();
      const double sec = std::chrono::duration<double>(t1 - t0).count();
      return std::tuple{sec, book.book_checksum(), sink.count, sink.hash_state, book.top_of_book(),
                        book.active_order_count()};
    };

    auto run_spsc = [&]() {
      lob::SpscQueue<lob::WireMessage> q(1 << 16);
      lob::PoolBook book({tape.header.min_price, tape.header.max_price, 1'000'000});
      lob::CountingTradeSink sink{};

      const auto t0 = std::chrono::steady_clock::now();
      std::thread consumer([&]() {
        (void)lob::pin_current_thread(1);
        lob::WireMessage msg{};
        while (true) {
          if (!q.try_pop(msg)) continue;
          if ((msg.flags & lob::kFlagEndOfStream) != 0) break;
          (void)book.process(lob::decode_wire(msg), sink);
        }
      });

      (void)lob::pin_current_thread(0);
      for (const auto& m : tape.messages) {
        while (!q.try_push(m)) {
        }
      }
      lob::WireMessage eos{};
      eos.flags = lob::kFlagEndOfStream;
      while (!q.try_push(eos)) {
      }
      consumer.join();
      const auto t1 = std::chrono::steady_clock::now();
      const double sec = std::chrono::duration<double>(t1 - t0).count();
      return std::tuple{sec, book.book_checksum(), sink.count, sink.hash_state, book.top_of_book(),
                        book.active_order_count()};
    };

    auto print_res = [&](const std::string& label, auto res) {
      const auto& [sec, checksum, trades, trade_hash, tob, active] = res;
      std::cout << std::fixed << std::setprecision(2) << "[" << label << "] "
                << (static_cast<double>(n) / sec / 1e6) << " M ops/sec (" << (sec * 1e3)
                << " ms) | trades=" << trades << " | active=" << active << " | BBO=" << tob.best_bid
                << "@" << tob.best_bid_qty << " x " << tob.best_ask << "@" << tob.best_ask_qty
                << " | checksum=0x" << std::hex << checksum << " | trade_hash=0x" << trade_hash
                << std::dec << "\n";
    };

    if (engine == "pool") {
      print_res("PoolBook", run_pool());
    } else if (engine == "baseline") {
      print_res("BaselineBook", run_baseline());
    } else if (engine == "spsc") {
      print_res("SPSC+PoolBook", run_spsc());
    } else if (engine == "verify") {
      auto b = run_baseline();
      auto p = run_pool();
      auto s = run_spsc();
      print_res("BaselineBook ", b);
      print_res("PoolBook     ", p);
      print_res("SPSC+PoolBook", s);
      if (std::get<1>(b) != std::get<1>(p) || std::get<1>(b) != std::get<1>(s) ||
          std::get<3>(b) != std::get<3>(p) || std::get<3>(b) != std::get<3>(s)) {
        std::cerr << "ERROR: Checksum/trade mismatch across engines!\n";
        return 2;
      }
      std::cout << "VERIFIED: All three engines produced bit-identical L3 book state and trade stream.\n";
    } else {
      print_usage();
      return 1;
    }
    return 0;
  }

  print_usage();
  return 1;
}
