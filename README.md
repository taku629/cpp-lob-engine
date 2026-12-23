# cpp-lob-engine

A deterministic, zero-allocation **C++20 Level-3 Limit Order Book, Matching Engine, and Lock-Free SPSC Market-Data Replay Pipeline**, benchmarked honestly against an idiomatic STL reference implementation.

## Highlights

- **Strict integer fixed-point domain model**: prices are `int64_t` ticks (never floating point), with full support for **GTC Limit**, **IOC**, **FOK** (atomic all-or-nothing pre-check), **PostOnly** (maker-only), **Market**, **Cancel**, and **Modify** (size-down preserves FIFO queue priority; size-up or reprice loses priority).
- **Zero heap allocations on the hot path**: verified with a global `operator new` instrumentation test (`222,091` allocations in `BaselineBook` vs **`0` allocations** in `PoolBook` across 303,000 mixed events).
- **Bit-identical correctness guarantee**: 550,000+ randomized differential fuzzing events compare `PoolBook` against the STL `BaselineBook` oracle on every `OrderResult`, every `Trade`, `TopOfBook`, and a deterministic 64-bit FNV-1a L3 `book_checksum()`, plus deep internal invariant checks, **ASan + UBSan**, and **ThreadSanitizer** (zero data races).
- **2.5×–2.9× throughput speedup & 3× lower median latency**: up to **21.44 M ops/sec (46.7 ns/op)** single-threaded and **18.92 M msgs/sec** across a 2-thread pinned lock-free SPSC ring buffer.

---

## Architecture

| Component | Baseline (`BaselineBook`, V0) | Optimized (`PoolBook`, V1) | Pipeline (`SpscQueue` + `PoolBook`, V2) |
|---|---|---|---|
| Price levels | `std::map<Price, Level>` | Direct-indexed flat array + **3-level 64-bit `HierarchicalBitmap`** (`TZCNT`/`LZCNT`, O(1) BBO & sweep) | Same as V1 |
| Order storage | `std::list<Order>` (heap alloc per order) | Pre-allocated **slab pool** + **intrusive doubly-linked list** using 32-bit indices (LIFO free-list for cache locality) | Same as V1 |
| Order ID lookup | `std::unordered_map` (chained nodes) | Open-addressed **`FlatOrderMap`** with SplitMix64 hash & **backward-shift deletion** (zero tombstones) | Same as V1 |
| Concurrency | Single-threaded | Single-threaded | **Lock-free SPSC ring buffer** (`alignas(64)` cache-line isolation, cached remote head/tail, `acquire`/`release` ordering, batch-64 pop) |
| Hot-path `malloc` | 222,091 / 303k events | **0** | **0** |

```
[48B Binary Wire Tape] ──(Core 0: Producer)──▶ [Lock-Free SPSC Ring Buffer] ──(Core 1: Consumer)──▶ [PoolBook Matching Engine]
                                                alignas(64) head/tail                                 Slab Pool + Intrusive FIFO
                                                cached indices + acquire/release                      3-Level Bitmap + FlatOrderMap
```

---

## Benchmark Results

Measured on Linux x86_64 (`Intel Xeon @ 2.30 GHz`, 4 cores, L1d 64 KiB, L2 512 KiB, L3 45 MiB), compiled with `g++ 13.3.0 -std=c++20 -O3 -march=native`.
Per-event latencies are timed with calibrated `rdtsc` (`0.4349 ns/tick`, measurement overhead `10.67 ns/call`). Throughput (`M ops/s`, `Avg(ns)`) is measured in a separate uninstrumented pass without per-event timer calls.

### 1. Throughput & Latency Percentiles (1,000,000 realistic mixed L3 events, 2,000 resting orders/side)

| Engine | Throughput (M ops/s) | Uninstrumented Avg (ns) | p50 (ns) | p90 (ns) | p99 (ns) | p99.9 (ns) |
|---|---:|---:|---:|---:|---:|---:|
| `BaselineBook` (STL) | 7.80 | 128.25 | 123.0 | 197.0 | 397.0 | 714.0 |
| **`PoolBook` (32k cap, L2/L3-hot)** | **19.31** (**2.48×**) | **51.79** | **41.0** (**3.00×**) | **85.0** | **209.0** | **456.0** |
| `PoolBook` (1M cap ablation, 32 MB map) | 8.90 | 112.31 | 41.0 | 169.0 | 373.0 | 611.0 |

![Latency Percentiles](docs/benchmarks/latency_percentiles.svg)

> **Cache-hierarchy ablation finding**: Using the exact same `PoolBook` code with an over-provisioned 1,000,000-slot `FlatOrderMap` (32 MB) drops throughput from **19.31 M ops/s → 8.90 M ops/s** because random SplitMix64 probes spill out of L2/L3 cache. Sizing the hash table to realistic peak active depth (`32,768` slots ≈ 1 MB) more than doubles throughput while keeping 0 dynamic allocations.

### 2. Operation Breakdown (500,000 mixed events, `rdtsc` ns)

| Operation | `BaselineBook` p50 / p99 (ns) | `PoolBook` p50 / p99 (ns) | Median Speedup |
|---|---:|---:|---:|
| `Add` (passive) | 134.0 / 317.0 | **40.0 / 190.0** | **3.35×** |
| `Add` (crossing / match) | 133.0 / 478.0 | **77.0 / 308.0** | **1.73×** |
| `Cancel` | 112.0 / 273.0 | **51.0 / 214.0** | **2.20×** |
| `Modify` | 53.0 / 430.0 | **29.0 / 206.5** | **1.83×** |

### 3. Book Depth Scaling (400,000 mixed events per setting)

| Resting Depth / Side | `BaselineBook` M ops/s (p99.9 ns) | `PoolBook` M ops/s (p99.9 ns) | Throughput Speedup |
|---|---:|---:|---:|
| 500 orders/side | 7.65 (602 ns) | **20.14** (**359 ns**) | **2.63×** |
| 5,000 orders/side | 7.29 (874 ns) | **21.44** (**440 ns**) | **2.94×** |
| 25,000 orders/side | 5.30 (1,533 ns) | **10.15** (**664 ns**) | **1.92×** |

![Throughput vs Depth](docs/benchmarks/throughput_vs_depth.svg)

### 4. Two-Thread Pinned Lock-Free SPSC Pipeline (Core 0 → Core 1)

| Mode | Throughput (M msgs/s) | Avg (ns) | p50 (ns) | p90 (ns) | p99 (ns) |
|---|---:|---:|---:|---:|---:|
| `SPSC-Single` (1 msg/pop, unpaced) | 10.78 | 92.79 | — | — | — |
| **`SPSC-Batch64` (up to 64/pop, unpaced)** | **18.92** | **52.85** | — | — | — |
| `SPSC+PoolBook` paced wire-to-book (200k msgs/s) | — | 3,387.52 | **362.0** | **894.1** | 87,749.3* |

*\*Honest measurement note*: `p99` / `p99.99` spikes in the tens of microseconds reflect Linux OS scheduler preemption on a shared cloud VM without `isolcpus`, `nohz_full`, or `SCHED_FIFO` real-time priority. All results are reproducible from `docs/benchmarks/results.json`.

---

## Build, Test, and Reproduce

```bash
# 1. Release build + full unit / differential fuzz / SPSC / zero-alloc test suite
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release
ctest --test-dir build-release --output-on-failure -V

# 2. AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLOB_ENABLE_SANITIZERS=ON
cmake --build build-asan --target test_orderbook test_diff_fuzz test_spsc
ctest --test-dir build-asan -R "test_orderbook|test_diff_fuzz|test_spsc" --output-on-failure

# 3. ThreadSanitizer (verifies zero data races on lock-free SPSC queue)
cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLOB_ENABLE_TSAN=ON
cmake --build build-tsan --target test_spsc
./build-tsan/test_spsc

# 4. Run full benchmark suite & regenerate SVG charts
./build-release/lob_bench docs/benchmarks/results.json
python3 scripts/plot_benchmarks.py docs/benchmarks/results.json

# 5. Generate and replay a 48-byte binary L3 tape across all 3 engines
./build-release/lob_replay generate /tmp/market_500k.tape 500000
./build-release/lob_replay replay /tmp/market_500k.tape verify
```

---

## Project Layout

```text
include/lob/
  types.hpp                 # Fixed-point Price/Qty/OrderId, order types, sinks, FNV-1a checksum
  flat_order_map.hpp        # Zero-alloc open-addressed hash table (SplitMix64 + backward-shift delete)
  hierarchical_bitmap.hpp   # 3-level 64-bit TZCNT/LZCNT bitmap (O(1) BBO & multi-level sweep)
  baseline_book.hpp         # V0 STL reference engine (oracle + latency baseline)
  pool_book.hpp             # V1 Zero-alloc slab pool + intrusive FIFO + flat levels + bitmap
  spsc_queue.hpp            # V2 Cache-line-padded lock-free SPSC ring buffer (single + batch pop)
  wire_protocol.hpp         # Fixed 48-byte binary wire message & tape reader/writer
  workload.hpp              # Realistic L3 order-flow generator, latency percentiles, core pinning
src/replay_cli.cpp          # Binary tape generator & multi-engine replay verifier
benchmarks/bench_main.cpp   # Uninstrumented throughput, rdtsc latency, cache ablation, SPSC bench
tests/
  test_orderbook.cpp        # Unit tests for all order types, FIFO rules, bitmap & flat map boundaries
  test_diff_fuzz.cpp        # 550,000-event differential fuzzing + deep invariant verifier
  test_spsc.cpp             # 3M-message lock-free ordering & 2-thread end-to-end replay check
  test_zero_alloc.cpp       # Global operator-new hook proving 0 hot-path heap allocations
scripts/plot_benchmarks.py  # Zero-dependency SVG chart generator
```

## License

MIT
