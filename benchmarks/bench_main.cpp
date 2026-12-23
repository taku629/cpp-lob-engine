#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#include <x86intrin.h>
#endif

#include "lob/baseline_book.hpp"
#include "lob/itch50.hpp"
#include "lob/pool_book.hpp"
#include "lob/signals.hpp"
#include "lob/spsc_queue.hpp"
#include "lob/wire_protocol.hpp"
#include "lob/workload.hpp"

namespace {

using Clock = std::chrono::steady_clock;

inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
  _mm_pause();
#endif
}

[[nodiscard]] inline std::uint64_t rdtsc_now() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
  return __rdtsc();
#else
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
          .count());
#endif
}

// Calibrates TSC ticks per nanosecond over a 50 ms window.
struct TscCalibrator {
  double ns_per_tick  = 1.0;
  double overhead_ns  = 0.0;

  void calibrate() {
#if defined(__x86_64__) || defined(_M_X64)
    const auto t0 = Clock::now();
    const std::uint64_t c0 = rdtsc_now();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::uint64_t c1 = rdtsc_now();
    const auto t1 = Clock::now();
    const double elapsed_ns =
        static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    ns_per_tick = elapsed_ns / static_cast<double>(c1 - c0);
#else
    ns_per_tick = 1.0;
#endif
    constexpr std::size_t kCal = 200'000;
    const std::uint64_t s0 = rdtsc_now();
    std::uint64_t sink = 0;
    for (std::size_t i = 0; i < kCal; ++i) {
      sink += rdtsc_now();
    }
    const std::uint64_t s1 = rdtsc_now();
    overhead_ns = (static_cast<double>(s1 - s0) * ns_per_tick) / static_cast<double>(kCal);
    if (sink == 0) std::cerr << "";
  }

  [[nodiscard]] std::uint64_t delta_ns(std::uint64_t start, std::uint64_t end) const noexcept {
    if (end <= start) return 0;
    return static_cast<std::uint64_t>(static_cast<double>(end - start) * ns_per_tick);
  }
};

struct BenchRow {
  std::string       name;
  std::string       engine;
  std::size_t       events = 0;
  double            throughput_mops = 0.0;
  double            avg_ns_uninstrumented = 0.0;
  lob::LatencyStats latency;
  std::uint64_t     checksum = 0;
};

template <typename Book>
BenchRow run_single_thread_bench(const std::string& label, const std::string& engine,
                                 const lob::WorkloadConfig& cfg, std::size_t max_orders,
                                 const std::vector<lob::OrderRequest>& events,
                                 const TscCalibrator& tsc) {
  BenchRow row{};
  row.name = label;
  row.engine = engine;
  row.events = events.size();

  // Pass 1: Pure uninstrumented throughput (no per-event timer calls).
  {
    Book book({cfg.min_price, cfg.max_price, max_orders});
    lob::CountingTradeSink sink{};
    const auto t0 = Clock::now();
    for (const auto& ev : events) {
      (void)book.process(ev, sink);
    }
    const auto t1 = Clock::now();
    const double sec = std::chrono::duration<double>(t1 - t0).count();
    row.throughput_mops = static_cast<double>(events.size()) / sec / 1e6;
    row.avg_ns_uninstrumented = (sec * 1e9) / static_cast<double>(events.size());
    row.checksum = book.book_checksum();
  }

  // Pass 2: Per-event rdtsc latency percentiles after warmup.
  {
    Book book({cfg.min_price, cfg.max_price, max_orders});
    lob::NullTradeSink sink{};
    const std::size_t warmup = std::min<std::size_t>(50'000, events.size() / 5);
    std::vector<std::uint64_t> samples;
    samples.reserve(events.size() - warmup);

    for (std::size_t i = 0; i < warmup; ++i) {
      (void)book.process(events[i], sink);
    }

    const auto t0 = Clock::now();
    for (std::size_t i = warmup; i < events.size(); ++i) {
      const std::uint64_t c0 = rdtsc_now();
      (void)book.process(events[i], sink);
      const std::uint64_t c1 = rdtsc_now();
      samples.push_back(tsc.delta_ns(c0, c1));
    }
    const auto t1 = Clock::now();
    const double wall_sec = std::chrono::duration<double>(t1 - t0).count();
    row.latency = lob::compute_latency_stats(std::move(samples), wall_sec);
  }

  return row;
}

template <typename Book>
void run_op_breakdown(const std::string& engine, const lob::WorkloadConfig& cfg,
                      std::size_t max_orders, const std::vector<lob::OrderRequest>& events,
                      const TscCalibrator& tsc, std::vector<BenchRow>& out_rows) {
  Book book({cfg.min_price, cfg.max_price, max_orders});
  lob::NullTradeSink sink{};
  const std::size_t warmup = std::min<std::size_t>(50'000, events.size() / 5);

  std::vector<std::uint64_t> add_passive_ns;
  std::vector<std::uint64_t> add_match_ns;
  std::vector<std::uint64_t> cancel_ns;
  std::vector<std::uint64_t> modify_ns;
  add_passive_ns.reserve(events.size() / 2);
  add_match_ns.reserve(events.size() / 6);
  cancel_ns.reserve(events.size() / 2);
  modify_ns.reserve(events.size() / 8);

  for (std::size_t i = 0; i < warmup; ++i) {
    (void)book.process(events[i], sink);
  }
  for (std::size_t i = warmup; i < events.size(); ++i) {
    const auto& ev = events[i];
    const std::uint64_t c0 = rdtsc_now();
    const auto res = book.process(ev, sink);
    const std::uint64_t dt = tsc.delta_ns(c0, rdtsc_now());
    if (ev.action == lob::ActionType::Add) {
      if (res.trade_count > 0) {
        add_match_ns.push_back(dt);
      } else {
        add_passive_ns.push_back(dt);
      }
    } else if (ev.action == lob::ActionType::Cancel) {
      cancel_ns.push_back(dt);
    } else {
      modify_ns.push_back(dt);
    }
  }

  auto push_row = [&](const std::string& op, std::vector<std::uint64_t>& vec) {
    BenchRow r{};
    r.name = "op_" + op;
    r.engine = engine;
    r.events = vec.size();
    r.latency = lob::compute_latency_stats(std::move(vec), 0.0);
    r.avg_ns_uninstrumented = r.latency.mean_ns;
    out_rows.push_back(std::move(r));
  };

  push_row("add_passive", add_passive_ns);
  push_row("add_match", add_match_ns);
  push_row("cancel", cancel_ns);
  push_row("modify", modify_ns);
}

BenchRow run_spsc_throughput_bench(const lob::WorkloadConfig& cfg, std::size_t max_orders,
                                   const std::vector<lob::OrderRequest>& events, bool batched) {
  std::vector<lob::WireMessage> wire;
  wire.reserve(events.size());
  for (std::size_t i = 0; i < events.size(); ++i) {
    wire.push_back(lob::encode_wire(events[i], static_cast<lob::SeqNum>(i + 1)));
  }

  lob::SpscQueue<lob::WireMessage> q(1 << 16);
  lob::PoolBook book({cfg.min_price, cfg.max_price, max_orders});
  lob::CountingTradeSink sink{};
  std::atomic<bool> consumer_ready{false};

  std::thread consumer([&]() {
    (void)lob::pin_current_thread(1);
    consumer_ready.store(true, std::memory_order_release);
    if (!batched) {
      lob::WireMessage msg{};
      while (true) {
        if (!q.try_pop(msg)) {
          cpu_relax();
          continue;
        }
        if ((msg.flags & lob::kFlagEndOfStream) != 0) break;
        (void)book.process(lob::decode_wire(msg), sink);
      }
    } else {
      std::array<lob::WireMessage, 64> buf{};
      bool done = false;
      while (!done) {
        const std::size_t n = q.try_pop_batch(buf.data(), buf.size());
        if (n == 0) {
          cpu_relax();
          continue;
        }
        for (std::size_t i = 0; i < n; ++i) {
          if ((buf[i].flags & lob::kFlagEndOfStream) != 0) {
            done = true;
            break;
          }
          (void)book.process(lob::decode_wire(buf[i]), sink);
        }
      }
    }
  });

  (void)lob::pin_current_thread(0);
  while (!consumer_ready.load(std::memory_order_acquire)) {
    cpu_relax();
  }

  const auto t0 = Clock::now();
  for (const auto& m : wire) {
    while (!q.try_push(m)) {
      cpu_relax();
    }
  }
  lob::WireMessage eos{};
  eos.flags = lob::kFlagEndOfStream;
  while (!q.try_push(eos)) {
    cpu_relax();
  }
  consumer.join();
  const auto t1 = Clock::now();

  const double sec = std::chrono::duration<double>(t1 - t0).count();
  BenchRow row{};
  row.name = batched ? "spsc_2thread_batch64_tput" : "spsc_2thread_single_tput";
  row.engine = batched ? "SPSC-Batch64" : "SPSC-Single";
  row.events = events.size();
  row.throughput_mops = static_cast<double>(events.size()) / sec / 1e6;
  row.avg_ns_uninstrumented = (sec * 1e9) / static_cast<double>(events.size());
  row.checksum = book.book_checksum();
  return row;
}

BenchRow run_spsc_paced_latency_bench(const lob::WorkloadConfig& cfg, std::size_t max_orders,
                                      const std::vector<lob::OrderRequest>& events,
                                      std::uint64_t pace_ns, const TscCalibrator& tsc) {
  const std::size_t n = std::min<std::size_t>(events.size(), 120'000);
  const std::size_t warmup = 20'000;

  std::vector<lob::WireMessage> wire;
  wire.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    wire.push_back(lob::encode_wire(events[i], static_cast<lob::SeqNum>(i + 1)));
  }

  lob::SpscQueue<lob::WireMessage> q(1 << 14);
  lob::PoolBook book({cfg.min_price, cfg.max_price, max_orders});
  lob::NullTradeSink sink{};
  std::vector<std::uint64_t> samples;
  samples.reserve(n - warmup);
  std::atomic<bool> consumer_ready{false};

  std::thread consumer([&]() {
    (void)lob::pin_current_thread(1);
    consumer_ready.store(true, std::memory_order_release);
    lob::WireMessage msg{};
    std::size_t seen = 0;
    while (true) {
      if (!q.try_pop(msg)) {
        cpu_relax();
        continue;
      }
      if ((msg.flags & lob::kFlagEndOfStream) != 0) break;
      const std::uint64_t send_tsc = msg.timestamp;
      (void)book.process(lob::decode_wire(msg), sink);
      const std::uint64_t done_tsc = rdtsc_now();
      if (seen >= warmup) {
        samples.push_back(tsc.delta_ns(send_tsc, done_tsc));
      }
      ++seen;
    }
  });

  (void)lob::pin_current_thread(0);
  while (!consumer_ready.load(std::memory_order_acquire)) {
    cpu_relax();
  }

  const std::uint64_t pace_ticks =
      static_cast<std::uint64_t>(static_cast<double>(pace_ns) / tsc.ns_per_tick);
  const std::uint64_t start_tsc = rdtsc_now();
  for (std::size_t i = 0; i < n; ++i) {
    const std::uint64_t target = start_tsc + i * pace_ticks;
    while (rdtsc_now() < target) {
      cpu_relax();
    }
    wire[i].timestamp = rdtsc_now();
    while (!q.try_push(wire[i])) {
      cpu_relax();
    }
  }
  lob::WireMessage eos{};
  eos.flags = lob::kFlagEndOfStream;
  while (!q.try_push(eos)) {
    cpu_relax();
  }
  consumer.join();

  BenchRow row{};
  row.name = "spsc_2thread_paced_wire_to_book";
  row.engine = "SPSC+PoolBook";
  row.events = samples.size();
  row.latency = lob::compute_latency_stats(std::move(samples), 0.0);
  row.avg_ns_uninstrumented = row.latency.mean_ns;
  row.checksum = book.book_checksum();
  return row;
}

void print_table(const std::vector<BenchRow>& rows) {
  std::cout << "\n"
            << std::left << std::setw(32) << "Benchmark" << std::setw(18) << "Engine"
            << std::right << std::setw(10) << "M ops/s" << std::setw(10) << "Avg(ns)"
            << std::setw(9) << "p50(ns)" << std::setw(9) << "p90(ns)" << std::setw(9) << "p99(ns)"
            << std::setw(10) << "p99.9(ns)" << std::setw(11) << "p99.99(ns)" << "\n"
            << std::string(118, '-') << "\n";
  for (const auto& r : rows) {
    std::cout << std::left << std::setw(32) << r.name << std::setw(18) << r.engine << std::right
              << std::fixed << std::setprecision(2) << std::setw(10) << r.throughput_mops
              << std::setw(10) << r.avg_ns_uninstrumented << std::setprecision(1) << std::setw(9)
              << r.latency.p50_ns << std::setw(9) << r.latency.p90_ns << std::setw(9)
              << r.latency.p99_ns << std::setw(10) << r.latency.p999_ns << std::setw(11)
              << r.latency.p9999_ns << "\n";
  }
}

void write_json(const std::string& path, const TscCalibrator& tsc,
                const std::vector<BenchRow>& rows) {
  std::ofstream out(path);
  out << "{\n";
  out << "  \"clock_overhead_ns\": " << std::fixed << std::setprecision(2) << tsc.overhead_ns
      << ",\n";
  out << "  \"tsc_ns_per_tick\": " << std::setprecision(6) << tsc.ns_per_tick << ",\n";
  out << "  \"results\": [\n";
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const auto& r = rows[i];
    out << "    {\n";
    out << "      \"name\": \"" << r.name << "\",\n";
    out << "      \"engine\": \"" << r.engine << "\",\n";
    out << "      \"events\": " << r.events << ",\n";
    out << "      \"throughput_mops\": " << std::setprecision(4) << r.throughput_mops << ",\n";
    out << "      \"avg_ns_uninstrumented\": " << std::setprecision(2) << r.avg_ns_uninstrumented
        << ",\n";
    out << "      \"min_ns\": " << r.latency.min_ns << ",\n";
    out << "      \"mean_ns\": " << r.latency.mean_ns << ",\n";
    out << "      \"p50_ns\": " << r.latency.p50_ns << ",\n";
    out << "      \"p90_ns\": " << r.latency.p90_ns << ",\n";
    out << "      \"p99_ns\": " << r.latency.p99_ns << ",\n";
    out << "      \"p999_ns\": " << r.latency.p999_ns << ",\n";
    out << "      \"p9999_ns\": " << r.latency.p9999_ns << ",\n";
    out << "      \"max_ns\": " << r.latency.max_ns << "\n";
    out << "    }" << (i + 1 < rows.size() ? "," : "") << "\n";
  }
  out << "  ]\n}\n";
}

}  // namespace

int main(int argc, char** argv) {
  const std::string json_out = (argc >= 2) ? argv[1] : "";

  TscCalibrator tsc{};
  tsc.calibrate();
  std::cout << "Calibrated rdtsc: " << std::fixed << std::setprecision(4) << tsc.ns_per_tick
            << " ns/tick (" << std::setprecision(2) << (1.0 / tsc.ns_per_tick)
            << " GHz), overhead: " << tsc.overhead_ns << " ns/call\n";

  std::vector<BenchRow> rows;

  // 1. Main realistic L3 workload (1,000,000 events, 2,000 initial orders/side).
  {
    lob::WorkloadConfig cfg{};
    cfg.num_events = 1'000'000;
    cfg.seed_orders = 2'000;
    cfg.seed = 2026;
    const auto events = lob::generate_realistic_workload(cfg);
    constexpr std::size_t kSizedCap = 32'768;  // L2/L3 cache-resident (~512 KB FlatOrderMap)

    auto r_base = run_single_thread_bench<lob::BaselineBook>("mixed_1m_depth2k", "BaselineBook",
                                                             cfg, kSizedCap, events, tsc);
    auto r_pool = run_single_thread_bench<lob::PoolBook>("mixed_1m_depth2k", "PoolBook", cfg,
                                                         kSizedCap, events, tsc);
    // Cache-sizing ablation: over-sized 1M capacity (32 MB FlatOrderMap thrashing L2/L3).
    auto r_pool_1m = run_single_thread_bench<lob::PoolBook>(
        "cache_ablation_1m_cap", "PoolBook-1MCap", cfg, 1'000'000, events, tsc);

    if (r_base.checksum != r_pool.checksum || r_pool.checksum != r_pool_1m.checksum) {
      std::cerr << "ERROR: Checksum mismatch in mixed_1m_depth2k!\n";
      return 1;
    }
    rows.push_back(r_base);
    rows.push_back(r_pool);
    rows.push_back(r_pool_1m);

    // Operation breakdown on 500k events.
    std::vector<lob::OrderRequest> sub(events.begin(), events.begin() + 500'000);
    run_op_breakdown<lob::BaselineBook>("BaselineBook", cfg, kSizedCap, sub, tsc, rows);
    run_op_breakdown<lob::PoolBook>("PoolBook", cfg, kSizedCap, sub, tsc, rows);

    // 2-thread SPSC pipeline throughput (single-pop and batch-64) + paced wire-to-book latency.
    auto r_spsc_single = run_spsc_throughput_bench(cfg, kSizedCap, events, false);
    auto r_spsc_batch = run_spsc_throughput_bench(cfg, kSizedCap, events, true);
    if (r_spsc_single.checksum != r_pool.checksum || r_spsc_batch.checksum != r_pool.checksum) {
      std::cerr << "ERROR: SPSC checksum mismatch!\n";
      return 1;
    }
    rows.push_back(r_spsc_single);
    rows.push_back(r_spsc_batch);
    rows.push_back(run_spsc_paced_latency_bench(cfg, kSizedCap, events, 5'000, tsc));
  }

  // 2. Book depth scaling sensitivity (500 vs 5,000 vs 25,000 resting orders/side).
  for (std::size_t depth : {500UL, 5'000UL, 25'000UL}) {
    lob::WorkloadConfig cfg{};
    cfg.num_events = 400'000;
    cfg.seed_orders = depth;
    cfg.seed = 100 + depth;
    const auto events = lob::generate_realistic_workload(cfg);
    const std::size_t cap = std::max<std::size_t>(16'384, depth * 6);
    const std::string tag = "depth_" + std::to_string(depth) + "_per_side";

    auto r_base = run_single_thread_bench<lob::BaselineBook>(tag, "BaselineBook", cfg, cap, events,
                                                             tsc);
    auto r_pool = run_single_thread_bench<lob::PoolBook>(tag, "PoolBook", cfg, cap, events, tsc);
    if (r_base.checksum != r_pool.checksum) {
      std::cerr << "ERROR: Checksum mismatch in " << tag << "!\n";
      return 1;
    }
    rows.push_back(r_base);
    rows.push_back(r_pool);
  }

  // 3. NASDAQ ITCH 5.0 binary big-endian decode + book update (500,000 messages).
  {
    const auto stream = lob::itch50::generate_sample_itch_stream(500'000, 1, 5050);

    auto run_itch = [&]<typename Book>(const std::string& eng) {
      Book book({10'000, 30'000, 65'536});
      const auto t0 = Clock::now();
      const auto st = lob::itch50::replay_stream(stream, book, 1, 100);
      const auto t1 = Clock::now();
      const double sec = std::chrono::duration<double>(t1 - t0).count();
      BenchRow r{};
      r.name = "itch50_500k_decode_replay";
      r.engine = eng;
      r.events = st.total_msgs;
      r.throughput_mops = static_cast<double>(st.total_msgs) / sec / 1e6;
      r.avg_ns_uninstrumented = (sec * 1e9) / static_cast<double>(st.total_msgs);
      r.checksum = book.book_checksum();
      return r;
    };

    auto r_ib = run_itch.template operator()<lob::BaselineBook>("BaselineBook");
    auto r_ip = run_itch.template operator()<lob::PoolBook>("PoolBook");
    if (r_ib.checksum != r_ip.checksum) {
      std::cerr << "ERROR: ITCH 5.0 checksum mismatch!\n";
      return 1;
    }
    rows.push_back(r_ib);
    rows.push_back(r_ip);
  }

  // 4. Inline L1/L5 microstructure signal evaluation cost (OBI + Stoikov micro-price).
  {
    lob::WorkloadConfig cfg{};
    cfg.num_events = 200'000;
    cfg.seed_orders = 2'000;
    cfg.seed = 77;
    const auto events = lob::generate_realistic_workload(cfg);
    lob::PoolBook book({cfg.min_price, cfg.max_price, 32'768});
    lob::RollingTfiSink<64> tfi{};
    double accum = 0.0;
    const auto t0 = Clock::now();
    for (const auto& ev : events) {
      (void)book.process(ev, tfi);
      const auto sig = lob::compute_microstructure(book);
      accum += sig.micro_price + sig.l5_obi + tfi.tfi();
    }
    const auto t1 = Clock::now();
    if (accum == -1e300) std::cerr << "";
    const double sec = std::chrono::duration<double>(t1 - t0).count();
    BenchRow r{};
    r.name = "pool_plus_l5_signals_tfi";
    r.engine = "PoolBook+Signals";
    r.events = events.size();
    r.throughput_mops = static_cast<double>(events.size()) / sec / 1e6;
    r.avg_ns_uninstrumented = (sec * 1e9) / static_cast<double>(events.size());
    rows.push_back(r);
  }

  print_table(rows);
  if (!json_out.empty()) {
    write_json(json_out, tsc, rows);
    std::cout << "\nWrote JSON results to " << json_out << "\n";
  }
  return 0;
}
