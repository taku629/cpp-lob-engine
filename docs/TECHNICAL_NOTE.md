# Technical Note: Designing a Deterministic Zero-Allocation C++20 Limit Order Book

**Author**: taku629  
**Repository**: `cpp-lob-engine`  
**Environment**: Linux x86_64 (`Intel Xeon @ 2.30 GHz`, L1d 64 KiB, L2 512 KiB, L3 45 MiB), `g++ 13.3.0 -std=c++20 -O3 -march=native`

---

## 1. Problem Statement & Design Objectives

Matching engines and exchange feed handlers operate under three strict constraints:
1. **Determinism**: identical event streams must produce bit-identical trade prints and resting L3 book state across single-threaded, multi-threaded, and reference implementations.
2. **Tail-latency predictability**: `malloc`/`free` lock contention, heap fragmentation, and pointer-chasing STL containers (`std::map`, `std::list`, `std::unordered_map`) create latency spikes at `p99` and `p99.9`.
3. **Protocol & exchange-rule completeness**: production engines must handle fixed-point integer ticks, GTC/IOC/FOK/PostOnly/Market TIFs, priority-preserving size-down modifies, Self-Trade Prevention (STP), Iceberg hidden-reserve replenishment, NASDAQ TotalView-ITCH 5.0 binary framing, and L2 incremental feed publication without allocating on the hot path.

---

## 2. Core Data-Structure Architecture

### 2.1 Replacing Pointer-Chasing STL Containers
A standard STL book (`BaselineBook`) performs 2–3 heap allocations per resting order (`std::list` node, `std::unordered_map` bucket node, and occasional `std::map` tree node). Across 303,000 realistic L3 events, `BaselineBook` triggers **222,091 heap allocations (9,773 KiB)**.

`PoolBook` eliminates all steady-state allocations (`0` allocations verified via a global `operator new` hook):
- **Fixed-capacity slab pool + intrusive doubly-linked FIFO queues**: every `OrderNode` is 64-byte aligned (`alignas(64)`) and linked via 32-bit pool indices (`prev`, `next`). Freed nodes are pushed onto a **LIFO free list**, maximizing L1/L2 cache reuse across high-churn market-maker quote/cancel cycles.
- **Direct-indexed price array + 3-level 64-bit `HierarchicalBitmap`**: up to $64^3 = 262,144$ price ticks are indexed in O(1). For 65,536 ticks, the entire 3-level bitmap consumes **8.1 KiB** (fitting inside L1d). Finding `best_bid`, `best_ask`, or the next populated level during a multi-level sweep executes in **3 hardware bit-scan instructions (`TZCNT`/`LZCNT` via `std::countr_zero`/`std::countl_zero`)**.
- **Open-addressed `FlatOrderMap` with SplitMix64 + backward-shift deletion**: eliminates node allocations and avoids tombstone accumulation over millions of add/cancel cycles by shifting colliding entries backward on erase. Passive `Limit` and `PostOnly` adds use a **single-probe fast path** (`insert_resting_single_probe`) rather than `find` + `insert`.

### 2.2 Cache-Hierarchy Sizing Ablation
Big-O complexity alone is insufficient on modern CPUs. Running the exact same `PoolBook` implementation with an over-provisioned 1,000,000-slot `FlatOrderMap` (32 MB) vs a realistically sized 32,768-slot table (~1 MB) on the same 1M-event workload (`2,000` resting orders/side) demonstrates the hardware cache boundary directly:

| Configuration | Throughput (M ops/s) | Avg (ns) | p50 (ns) | p99 (ns) |
|---|---:|---:|---:|---:|
| `BaselineBook` (STL) | 8.25 | 121.1 | 122 | 364 |
| `PoolBook` (1M cap, 32 MB hash table — L2/L3 spill) | 10.03 | 99.7 | 43 | 314 |
| **`PoolBook` (32k cap, ~1 MB — L2/L3 resident)** | **20.64** | **48.5** | **43** | **184** |

Sizing the open-addressed table to peak active book depth more than doubles throughput (`+2.06×`) and cuts `p99` latency by 41%.

---

## 3. Exchange Rules, Protocols & Concurrency

### 3.1 Exchange Matching Edge Cases
- **FOK atomicity**: pre-scans opposite-side liquidity (including hidden Iceberg reserves and accounting for STP halts) before mutating book state.
- **Self-Trade Prevention (`CancelNewest`, `CancelOldest`, `CancelBoth`)**: prevents wash trades by comparing `maker.trader_id == req.trader_id` before filling.
- **Iceberg (Hidden Reserve) Orders**: L2 feeds expose only `qty` (visible tip), while `hidden_qty` stays off-display. When a visible tip exhausts, `min(peak_qty, hidden_qty)` replenishes and `rotate_head_to_tail()` moves the node to the back of the price level's FIFO queue in O(1) with 0 allocations and 0 hash-table writes.

### 3.2 NASDAQ TotalView-ITCH 5.0 & Inline Microstructure Signals
- `itch50.hpp` decodes official big-endian wire frames (`A`, `F`, `E`, `C`, `X`, `D`, `U`) via unaligned `memcpy` + `__builtin_bswap*` at **14.21 M msgs/sec (70.4 ns/msg, 2.31× over STL)** with 0 allocations.
- `signals.hpp` computes Level-1 OBI, Stoikov volume-weighted micro-price, inverse-rank L5 OBI, and rolling Trade Flow Imbalance (TFI) inline at **8.14 M events/sec (122.9 ns/event)** with 0 allocations.
- `md_feed.hpp` diffs top-$K$ levels via a zero-allocation two-pointer merge to emit minimal 32-byte `L2Delta` incremental feed updates, verified 100% identical to full L2 snapshots via `ShadowL2Book`.

### 3.3 Lock-Free SPSC Concurrency
`SpscQueue<WireMessage>` isolates producer (`head_`, `cached_tail_`) and consumer (`tail_`, `cached_head_`) on separate 64-byte cache lines (`alignas(64)`) to prevent false sharing, uses cached remote indices to cut cross-core MESI coherency traffic, and relies exclusively on `memory_order_acquire`/`memory_order_release` (verified race-free under **ThreadSanitizer** across 3.2M messages). Batching consumer dequeues (`try_pop_batch(64)`) amortizes atomic release stores and lifts 2-core throughput from **10.36 → 18.85 M msgs/sec**.

---

## 4. Verification Methodology & Honest Limitations

- **Correctness**: 750,000+ randomized differential fuzzing events (standard mix + STP collision fuzzing + Iceberg fuzzing + ITCH 5.0 replay) assert bit-identical `OrderResult`, `Trade` streams, and 64-bit FNV-1a `book_checksum()` between `BaselineBook` and `PoolBook`, alongside deep structural invariant checks and **ASan + UBSan**.
- **Measurement caveats**: Per-event `rdtsc` timing adds ~12 ns/call overhead; throughput is therefore reported separately from uninstrumented runs. Under paced cross-core SPSC testing (200k msgs/sec), `p50` is **340 ns** and `p90` is **579 ns**, whereas `p99` (~104 µs) reflects OS scheduler preemption on a shared cloud VM without `isolcpus`, `nohz_full`, or `SCHED_FIFO`.
