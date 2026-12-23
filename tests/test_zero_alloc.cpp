#include <atomic>
#include <cstdlib>
#include <iostream>
#include <new>

#include "lob/baseline_book.hpp"
#include "lob/itch50.hpp"
#include "lob/pool_book.hpp"
#include "lob/signals.hpp"
#include "lob/workload.hpp"

namespace {
std::atomic<bool>          g_counting{false};
std::atomic<std::uint64_t> g_alloc_count{0};
std::atomic<std::uint64_t> g_alloc_bytes{0};
}  // namespace

void* operator new(std::size_t size) {
  if (g_counting.load(std::memory_order_relaxed)) {
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    g_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
  }
  if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
    return ptr;
  }
  throw std::bad_alloc();
}

void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }

int main() {
  lob::WorkloadConfig cfg{};
  cfg.num_events = 300'000;
  cfg.seed_orders = 1'500;
  cfg.seed = 202612;
  const auto events = lob::generate_realistic_workload(cfg);

  // 1. Measure BaselineBook heap allocations during steady-state matching
  lob::BaselineBook baseline({cfg.min_price, cfg.max_price, 1'000'000});
  lob::CountingTradeSink base_sink{};
  g_alloc_count.store(0);
  g_alloc_bytes.store(0);
  g_counting.store(true);
  for (const auto& ev : events) {
    (void)baseline.process(ev, base_sink);
  }
  g_counting.store(false);
  const auto base_allocs = g_alloc_count.load();
  const auto base_bytes = g_alloc_bytes.load();

  // 2. Measure PoolBook heap allocations during identical workload -> MUST BE 0
  lob::PoolBook pool({cfg.min_price, cfg.max_price, 1'000'000});
  lob::CountingTradeSink pool_sink{};
  g_alloc_count.store(0);
  g_alloc_bytes.store(0);
  g_counting.store(true);
  for (const auto& ev : events) {
    (void)pool.process(ev, pool_sink);
  }
  g_counting.store(false);
  const auto pool_allocs = g_alloc_count.load();
  const auto pool_bytes = g_alloc_bytes.load();

  std::cout << "Workload: " << events.size() << " events\n"
            << "  BaselineBook allocations: " << base_allocs << " (" << (base_bytes / 1024)
            << " KiB)\n"
            << "  PoolBook     allocations: " << pool_allocs << " (" << pool_bytes << " B)\n";

  if (pool_allocs != 0) {
    std::cerr << "ERROR: PoolBook performed " << pool_allocs << " heap allocations on hot path!\n";
    return 1;
  }
  if (base_allocs == 0) {
    std::cerr << "ERROR: Allocation hook did not capture BaselineBook allocations!\n";
    return 1;
  }
  if (pool.book_checksum() != baseline.book_checksum()) {
    std::cerr << "ERROR: Checksum mismatch!\n";
    return 1;
  }

  // 3. Also prove 0 heap allocations during NASDAQ ITCH 5.0 binary decode + replay + signals.
  const auto itch_stream = lob::itch50::generate_sample_itch_stream(100'000, 1, 5050);
  lob::PoolBook itch_book({10'000, 30'000, 65'536});
  lob::RollingTfiSink<64> tfi_sink{};
  g_alloc_count.store(0);
  g_alloc_bytes.store(0);
  g_counting.store(true);
  const auto st = lob::itch50::replay_stream(itch_stream, itch_book, 1, 100, tfi_sink);
  const auto sig = lob::compute_microstructure(itch_book);
  g_counting.store(false);
  const auto itch_allocs = g_alloc_count.load();
  std::cout << "  ITCH 5.0 (" << st.total_msgs << " msgs) + signals allocs: " << itch_allocs
            << " (valid=" << sig.valid << ", micro_px=" << sig.micro_price << ")\n";
  if (itch_allocs != 0 || !sig.valid) {
    std::cerr << "ERROR: ITCH 5.0 + signals performed " << itch_allocs << " allocations!\n";
    return 1;
  }

  std::cout << "ZERO-ALLOCATION HOT-PATH TEST PASSED!\n";
  return 0;
}
