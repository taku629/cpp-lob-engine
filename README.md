# cpp-lob-engine

[![CI](https://github.com/taku629/cpp-lob-engine/actions/workflows/ci.yml/badge.svg)](https://github.com/taku629/cpp-lob-engine/actions/workflows/ci.yml)
![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white)
![Zero Allocation](https://img.shields.io/badge/hot--path%20allocs-0-brightgreen)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

A deterministic, zero-allocation **C++20 Level-3 Limit Order Book, Matching Engine, NASDAQ TotalView-ITCH 5.0 Binary Decoder, Inline Microstructure Signal Engine, and Lock-Free SPSC Replay Pipeline**, benchmarked honestly against an idiomatic STL reference implementation.

## Highlights

- **Exchange-grade matching semantics**: strict integer fixed-point ticks (`int64_t`), **GTC Limit**, **IOC**, **FOK** (atomic all-or-nothing pre-check), **PostOnly**, **Market**, **Cancel**, **Modify** (size-down preserves FIFO queue priority; size-up/reprice loses priority), **Self-Trade Prevention (`CancelNewest`, `CancelOldest`, `CancelBoth`)**, and **Iceberg (hidden reserve) orders** with O(1) tail replenishment on visible clip exhaustion.
- **NASDAQ TotalView-ITCH 5.0 binary protocol (`itch50.hpp`)**: big-endian zero-copy decoder & encoder for official wire frames (`A`, `F`, `E`, `C`, `X`, `D`, `U`) achieving **14.21 M msgs/sec (70.4 ns/msg)** end-to-end decode + L3 book update with **0 heap allocations**.
- **Zero-allocation L2 incremental feed & inline microstructure signals (`md_feed.hpp`, `signals.hpp`)**: emits minimal 32-byte `L2Delta` incremental updates (verified 100% top-32 parity via `ShadowL2Book` across 42,489 deltas) and computes Level-1 OBI, Stoikov micro-price, inverse-rank L5 OBI, and rolling TFI inline at **8.14 M events/sec (122.9 ns/event total)**.
- **Zero heap allocations on the hot path**: verified with a global `operator new` hook (`222,091` allocations in `BaselineBook` vs **`0` allocations** in `PoolBook`, ITCH 5.0 replay, and microstructure signal extraction).
- **Bit-identical verification**: 750,000+ randomized differential fuzzing events (standard + 100k STP + 100k Iceberg + 102k ITCH 5.0 replay) prove `PoolBook` matches the STL `BaselineBook` oracle bit-for-bit on every `OrderResult`, `Trade`, `TopOfBook`, and 64-bit FNV-1a L3 `book_checksum()`, verified under **ASan + UBSan** and **ThreadSanitizer**.
- **Design write-up**: see [docs/TECHNICAL_NOTE.md](docs/TECHNICAL_NOTE.md) for a 2-page architecture & cache-hierarchy note.

---

## Architecture

| Component | Baseline (`BaselineBook`, V0) | Optimized (`PoolBook`, V1) | Pipeline (`SpscQueue` + `PoolBook`, V2) |
|---|---|---|---|
| Price levels | `std::map<Price, Level>` | Direct-indexed flat array + **3-level 64-bit `HierarchicalBitmap`** (`TZCNT`/`LZCNT`, O(1) BBO & sweep) | Same as V1 |
| Order storage | `std::list<Order>` (heap alloc per order) | Pre-allocated **slab pool** + **intrusive doubly-linked list** using 32-bit indices (LIFO free-list for cache locality) | Same as V1 |
| Order ID lookup | `std::unordered_map` (chained nodes) | Open-addressed **`FlatOrderMap`** with SplitMix64 hash & **backward-shift deletion** (zero tombstones) | Same as V1 |
| Protocols & Signals | Standard `OrderRequest` + ITCH 5.0 | Same + zero-alloc `top_levels_into` + `signals.hpp` | **Lock-free SPSC ring buffer** (`alignas(64)` cache-line isolation, cached remote head/tail, `acquire`/`release`, batch-64 pop) |
| Hot-path `malloc` | 222,091 / 303k events | **0** | **0** |

```
[NASDAQ ITCH 5.0 / 48B Tape] ─(Core 0: Producer)─▶ [Lock-Free SPSC Ring Buffer] ─(Core 1: Consumer)─▶ [PoolBook + STP + Inline Signals]
                                                    alignas(64) head/tail                               Slab Pool + Intrusive FIFO
                                                    cached indices + acquire/release                    3-Level Bitmap + FlatOrderMap
```

---

## Benchmark Results

Measured on Linux x86_64 (`Intel Xeon @ 2.30 GHz`, 4 cores, L1d 64 KiB, L2 512 KiB, L3 45 MiB), compiled with `g++ 13.3.0 -std=c++20 -O3 -march=native`.
Per-event latencies are timed with calibrated `rdtsc` (`0.4348 ns/tick`, measurement overhead `12.61 ns/call`). Throughput (`M ops/s`, `Avg(ns)`) is measured in a separate uninstrumented pass without per-event timer calls.

### 1. Throughput & Latency Percentiles (1,000,000 realistic mixed L3 events, 2,000 resting orders/side)

| Engine | Throughput (M ops/s) | Uninstrumented Avg (ns) | p50 (ns) | p90 (ns) | p99 (ns) | p99.9 (ns) |
|---|---:|---:|---:|---:|---:|---:|
| `BaselineBook` (STL) | 8.25 | 121.14 | 122.0 | 187.0 | 364.0 | 569.0 |
| **`PoolBook` (32k cap, L2/L3-hot)** | **20.64** (**2.50×**) | **48.46** | **43.0** (**2.84×**) | **80.0** | **184.0** | **377.0** |
| `PoolBook` (1M cap ablation, 32 MB map) | 10.03 | 99.70 | 43.0 | 160.0 | 314.0 | 540.0 |

![Latency Percentiles](docs/benchmarks/latency_percentiles.svg)

> **Cache-hierarchy ablation finding**: Running the exact same `PoolBook` code with an over-provisioned 1,000,000-slot `FlatOrderMap` (32 MB) halves throughput (**20.64 → 10.03 M ops/s**) because random SplitMix64 probes spill out of L2/L3 cache. Sizing the flat table to realistic peak active depth (`32,768` slots ≈ 1 MB) doubles throughput while preserving 0 dynamic allocations.

### 2. Operation Breakdown (500,000 mixed events, `rdtsc` ns)

| Operation | `BaselineBook` p50 / p99 (ns) | `PoolBook` p50 / p99 (ns) | Median Speedup |
|---|---:|---:|---:|
| `Add` (passive) | 135.0 / 317.0 | **43.0 / 140.0** | **3.14×** |
| `Add` (crossing / match) | 130.0 / 452.0 | **83.0 / 266.9** | **1.57×** |
| `Cancel` | 112.0 / 254.0 | **50.0 / 148.0** | **2.24×** |
| `Modify` | 56.0 / 416.0 | **30.0 / 173.0** | **1.87×** |

### 3. Book Depth Scaling, NASDAQ ITCH 5.0 Replay & Inline Signals

| Benchmark | `BaselineBook` M ops/s (Avg ns) | `PoolBook` M ops/s (Avg ns) | Speedup |
|---|---:|---:|---:|
| Depth 500 orders/side (400k events) | 7.87 (127.0 ns) | **21.95** (**45.6 ns**) | **2.79×** |
| Depth 5,000 orders/side (400k events) | 8.11 (123.3 ns) | **20.11** (**49.7 ns**) | **2.48×** |
| Depth 25,000 orders/side (400k events) | 6.93 (144.2 ns) | **11.81** (**84.7 ns**) | **1.70×** |
| **NASDAQ ITCH 5.0 binary decode + replay (500k msgs)** | 6.15 (162.7 ns) | **14.21** (**70.4 ns**) | **2.31×** |
| **`PoolBook` + L1/L5 OBI + Stoikov Micro-Price + TFI (200k)** | — | **8.14** (**122.9 ns**) | 0 alloc |

![Throughput vs Depth](docs/benchmarks/throughput_vs_depth.svg)

### 4. Two-Thread Pinned Lock-Free SPSC Pipeline (Core 0 → Core 1)

| Mode | Throughput (M msgs/s) | Avg (ns) | p50 (ns) | p90 (ns) | p99 (ns) |
|---|---:|---:|---:|---:|---:|
| `SPSC-Single` (1 msg/pop, unpaced) | 10.36 | 96.48 | — | — | — |
| **`SPSC-Batch64` (up to 64/pop, unpaced)** | **18.85** | **53.06** | — | — | — |
| `SPSC+PoolBook` paced wire-to-book (200k msgs/s) | — | 3,972.30 | **340.0** | **579.0** | 104,093.3* |

*\*Honest measurement note*: `p99` / `p99.99` spikes in the tens of microseconds reflect Linux OS scheduler preemption on a shared cloud VM without `isolcpus`, `nohz_full`, or `SCHED_FIFO` real-time priority. All results are reproducible from `docs/benchmarks/results.json`.

---

## Build, Test, and Reproduce

```bash
# 1. Release build + full unit / differential fuzz / STP / ITCH 5.0 / SPSC / zero-alloc suite
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release
ctest --test-dir build-release --output-on-failure -V

# 2. AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLOB_ENABLE_SANITIZERS=ON
cmake --build build-asan --target test_orderbook test_diff_fuzz test_spsc test_itch_stp_signals
ctest --test-dir build-asan -R "test_orderbook|test_diff_fuzz|test_spsc|test_itch_stp_signals" --output-on-failure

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
  types.hpp                 # Fixed-point Price/Qty/OrderId, STP modes, order types, sinks, FNV-1a checksum
  flat_order_map.hpp        # Zero-alloc open-addressed hash table (SplitMix64 + backward-shift delete)
  hierarchical_bitmap.hpp   # 3-level 64-bit TZCNT/LZCNT bitmap (O(1) BBO & multi-level sweep)
  baseline_book.hpp         # V0 STL reference engine (oracle + latency baseline)
  pool_book.hpp             # V1 Zero-alloc slab pool + intrusive FIFO + flat levels + bitmap + STP
  spsc_queue.hpp            # V2 Cache-line-padded lock-free SPSC ring buffer (single + batch pop)
  wire_protocol.hpp         # Fixed 48-byte binary wire message & tape reader/writer
  itch50.hpp                # Official NASDAQ TotalView-ITCH 5.0 big-endian binary decoder/encoder
  signals.hpp               # Zero-alloc L1/L5 OBI, Stoikov micro-price, and rolling TFI tracker
  workload.hpp              # Realistic L3 order-flow generator, latency percentiles, core pinning
src/replay_cli.cpp          # Binary tape generator & multi-engine replay verifier
benchmarks/bench_main.cpp   # Uninstrumented throughput, rdtsc latency, cache ablation, ITCH 5.0 & SPSC bench
tests/
  test_orderbook.cpp        # Unit tests for all order types, FIFO rules, bitmap & flat map boundaries
  test_diff_fuzz.cpp        # 550,000-event differential fuzzing + deep invariant verifier
  test_itch_stp_signals.cpp # STP modes, 100k STP fuzzing, ITCH 5.0 replay, microstructure signal checks
  test_spsc.cpp             # 3M-message lock-free ordering & 2-thread end-to-end replay check
  test_zero_alloc.cpp       # Global operator-new hook proving 0 hot-path allocs (LOB + ITCH 5.0 + signals)
scripts/plot_benchmarks.py  # Zero-dependency SVG chart generator
```

## License

MIT
