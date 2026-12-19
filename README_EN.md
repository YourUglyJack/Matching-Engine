# Low-Latency Limit Order Book & Matching Engine

[中文](README.md) · [English](README_EN.md)

**C++17 · Price-Time Priority · Multi-Symbol · Cache-Aware Data Structures · Benchmark**

A C++17 single-threaded limit order book and matching engine. It supports multiple symbols, limit and market orders, GTC / IOC / FOK, cancellations and modifications, and emits trade details, order execution reports, and book updates through a unified event interface.

The project follows a **Mechanism vs. Policy** architecture, decoupling order-book data structures from matching business rules. It provides two replaceable implementations: `MapBook`, based on STL containers, and `LadderBook`, optimized for low-latency scenarios. Both implementations are compared for performance and correctness under the same business logic and order flows.

In the local Docker benchmark, `LadderBook + Static Listener` improved throughput and latency over the `MapBook + Virtual Listener` baseline with concentrated and dispersed books:

| Throughput | P50 Latency | P99 Latency | P99.9 Latency |
| :---: | :---: | :---: | :---: |
| **+81%-164%** | **-34%-50%** | **-38%-54%** | **-41%-72%** |

> These figures measure engine processing performance for a specified order flow and exclude network transfer and request queueing. For experiment conditions and raw data, see [Benchmark](#4-benchmark).

## 1. Features

- **Matching:** Price-time priority (FIFO) with maker prices. Supports matching across multiple price levels and partial fills for multiple orders.
- **Order lifecycle:** Limit and market orders; GTC, IOC, FOK; cancellation by order ID; quantity reductions at the same price preserve time priority, while price changes or increases re-enter matching.
- **Multi-symbol:** Each symbol has an independent order book plus tick size, lot size, and price-band configuration.
- **Event-driven interface:** Synchronous listener callbacks emit unified `Trade`, `ExecReport`, and `BookUpdate` events, with global event sequence numbers and request-level timestamps.
- **Low-latency book:** Price ladders, intrusive lists, object pools, open-addressing indexes, non-empty-level bitmaps, cache-line alignment, and template-based static dispatch.
- **Performance and correctness:** Fixed-seed order flows, throughput and latency histograms, ablation experiments, heap allocation and growth statistics, event checksums, differential tests, and sanitizers.

## 2. Architecture

The matching engine receives three request types and uses unified order-book primitives to update the book. It converts internal operation results into events and synchronously dispatches them to downstream components through a listener.

<p align="center">
  <img src="docs/architecture.png" alt="Matching engine architecture: requests, engine, order book primitives, listener, and event types" width="720" />
</p>

**Input - Three request types**

| Request | Description |
| --- | --- |
| `NewOrder` | Submit a limit or market order with GTC / IOC / FOK. Market orders do not support GTC. |
| `CancelOrder` | Cancel an resting order by symbol and order ID. |
| `ModifyOrder` | Change the price or remaining quantity. Quantity reductions at the same price preserve time priority; price changes or increases re-enter matching. |

**Core - Component responsibilities**

- `BasicMatchingEngine<Book, Listener>`: Symbol routing, request validation, TIF handling, order lifecycle, and event generation.
- `MapBook` / `LadderBook`: Implement the same order-book primitives, including `match()`, `rest()`, `remove()`, `reduce()`, and `fillable_qty()`, to enforce price-time priority and maintain book state.
- `Listener`: Synchronously processes engine events, decoupling matching logic from downstream processing. Supports virtual-function and template-based static dispatch.

`match()` updates the order book and produces internal `Fill` results. The engine converts these results into trade details, maker/taker execution reports, and book updates. Cancellations, in-place reductions, and resting orders generate events directly from other book primitive results and do not need to pass through `Fill`.

**Output - Three event types**

| Event | Content | Intended use |
| --- | --- | --- |
| `Trade` | Maker/taker IDs, execution price, and quantity | Trade tape, clearing, and statistics |
| `ExecReport` | Accepted, rejected, partially filled, filled, cancelled, modified, and other order states | Execution reports for the order originator |
| `BookUpdate` | Symbol, side, price, and latest aggregate quantity at that level | Market-data publication and level-2 book reconstruction |

The three event types share a globally increasing sequence number, and events generated from the same request share one timestamp. The current project processes events through synchronous callbacks, text output, event logs, and checksums; it does not implement network market-data broadcast or an actual clearing system.

## 3. Order Book Design and Optimizations

### 3.1 MapBook - Reference implementation and baseline

Bids are ordered by descending price and asks by ascending price. Every non-empty price level maintains a FIFO order queue and a cached `total_qty`. An order-ID index stores the side, price, and list iterator for fast cancellation lookup.

```text
MapBook (one symbol)
├── bids: std::map<Price, PriceLevel, greater<Price>>
│   100 ──> [Order A] <-> [Order B]     best bid
│    99 ──> [Order C]
├── asks: std::map<Price, PriceLevel, less<Price>>
│   102 ──> [Order D] <-> [Order E]     best ask
│   104 ──> [Order F]
└── index: std::unordered_map<OrderId, Locator>
    ID B ──> { Buy, 100, iterator to Order B }
    ID E ──> { Sell, 102, iterator to Order E }
```

This structure is simple and suitable for sparse price spaces, but dynamic allocation of tree nodes, list nodes, and hash nodes, together with pointer chasing, increases hot-path cost. A lookup for a specific level is O(log P), where P is the number of non-empty levels. The order index is O(1) on average, and unlinking a list node with a known iterator is O(1), although the cancellation still needs to access the corresponding level.

### 3.2 LadderBook - Data layout

Each symbol maintains separate contiguous `Level` arrays for bids and asks, a non-empty-level bitmap, and cached `best` indexes. Live order nodes are owned by an object pool. Intrusive lists and the order-ID index share node addresses instead of copying order objects.

```mermaid
flowchart LR
    subgraph BOOK["LadderBook · one symbol"]
        subgraph BID["Bids: BookSide"]
            BL["vector of Level"]
            BB["LevelBitmap + best"]
            BB -.-> BL
        end
        subgraph ASK["Asks: BookSide"]
            AL["vector of Level"]
            AB["LevelBitmap + best"]
            AB -.-> AL
        end
        ID["OrderIdMap<br/>OrderId → LadderNode*"]
        subgraph POOL["ObjectPool · owns nodes"]
            N1["Node A"] <-->|prev / next| N2["Node B"]
            N3["Node C"]
            FREE["Free slots / LIFO stack"]
        end
        BL -->|FIFO head / tail| N1
        BL --> N2
        AL -->|FIFO head / tail| N3
        ID --> N1
        ID --> N2
        ID --> N3
    end
```

#### Price Ladder and Best Index

With a fixed price band and discrete tick size, valid prices map directly to array indexes:

- `index = (price - min_price) / tick_size`
- `price = min_price + index * tick_size`

For example, `min_price = 100` and `tick_size = 1`:

```text
Price          100   101   102   103   104   105   106   107
Index            0     1     2     3     4     5     6     7
Level         empty empty  FIFO empty empty  FIFO empty  FIFO
Occupancy bit    0     0     1     0     0     1     0     1
                            ^
                          best = 2
```

Lookup is O(1) and tree nodes do not need to be created or deleted. The current best price is read directly from `best`. It is updated immediately when a better level appears and is found again when the best level becomes empty. The cost is that empty levels consume array space, and the implementation depends on a preconfigured price band.

#### Intrusive List, Object Pool, and Cache-Line Alignment

```text
Level.orders (non-owning FIFO)
 head ──────> Node A <──────> Node B <──────> Node C <────── tail
                 ^               ^               ^
                 |               |               |
ObjectPool:    [ Node A ][ free ][ Node B ][ Node C ][ free ] ...
OrderIdMap:      id A ──> A       id B ──> B       id C ──> C
```

- `LadderNode` embeds `prev` / `next` pointers. Removal is O(1) when the node address is known, with no separate list-node allocation.
- The object pool allocates chunks and uses a LIFO free-pointer stack for reuse. Growth creates additional memory blocks, so addresses of existing nodes remain stable.
- `alignas(64)` and `static_assert(sizeof(LadderNode) == 64)` keep order nodes from crossing a 64-byte cache line on the target architecture.
- After a full fill or cancellation, the node is removed from the list and index before it is returned to the pool. Data required for `Fill` / `Removed` is preserved before returning the node, preventing access to released memory.

#### Open-Addressing Order-ID Index

`OrderIdMap` uses open addressing to store order IDs and `LadderNode*` values directly in a contiguous slot array.

```text
Slot index       0        1        2        3        4
             +--------+--------+--------+--------+--------+
             | empty  | id=11  | id=42  | empty  | id=97  |
             |        | ptr A  | ptr B  |        | ptr C  |
             +--------+--------+--------+--------+--------+
                        home=1 -> collision, probe next
```

Fibonacci hashing calculates the initial position, linear probing resolves collisions, and backward-shift deletion keeps probe chains contiguous without tombstones. Capacity is a power of two, maximum load factor is 50%, and capacity is preallocated from the estimated resting-order size.

Compared with node-based hash tables, this design reduces dynamic allocation and pointer chasing for hash nodes. Rehashing only moves IDs and node pointers, not the order nodes themselves. Growth should still be avoided on the measured hot path.

#### LevelBitmap - Next Best Price

Each `uint64_t` records occupancy for 64 price levels. The low bit represents the low price and the high bit represents the high price.

```text
Ladder index        0..63            64..127          128..191
Bitmap word         words[0]         words[1]         words[2]
                    000...000        000...000        000...100000
                       skip             skip               CTZ = 5

next non-empty index = 2 * 64 + 5 = 133
```

A level sets its bit when it becomes occupied and clears the bit when it becomes empty. For the next best ask, the search moves toward higher prices and uses CTZ (Count Trailing Zeros) to locate the lowest set bit. For the next best bid, the search moves backward and uses `63 - CLZ` to locate the highest set bit. Masks restrict searches within the starting integer, and a zero integer can be skipped as 64 levels at once.

With N levels in a price band, the worst-case bitmap search is O(ceil(N / 64)) words, while locating a bit within each word is O(1). This improves sparse-book search and tail latency, but does not guarantee better throughput for every order flow.

### 3.3 Static Polymorphism

```cpp
template <class Book, class Listener = EngineListener>
class BasicMatchingEngine;
```

`Book` and `Listener` are template parameters. This supports both legacy virtual-function listeners and concrete listener types that do not inherit from a base class, allowing the compiler to eliminate virtual dispatch and inline frequent callbacks. All combinations share the same matching logic and are used for fair ablation comparisons.

## 4. Benchmark

### 4.1 Methodology

- Fixed random seed 42; replay the same order flow through every implementation. Each profile uses 1 million requests, with the first 10% reserved for warm-up and the remaining requests measured.
- Throughput is timed across the complete measured interval and repeated five times with the median reported. Latency is measured in a separate replay using a logarithmic-linear histogram instead of retaining every sample.
- Per-request timing uses TSC on supported x86 platforms and falls back to `steady_clock` otherwise. Timing overhead is calibrated and reported at startup. The event-timestamp clock can be configured independently.
- The benchmark listener calculates an event checksum and also records heap allocation calls and object-pool/hash-table growth events during the measured interval.

### 4.2 Measured Results

The following logs are from a local Docker environment: Release build, GCC 11.4.0, `--engine-clock steady`, no CPU pinning. Tight and Wide profiles average approximately 19 and 587 non-empty levels per side, respectively.

| Metric | Tight: Baseline → Optimized | Wide: Baseline → Optimized |
| --- | ---: | ---: |
| Throughput (M req/s) | 8.66 → **15.65** (+81%) | 5.84 → **15.41** (+164%) |
| P50 (ns) | 125 → **83** (-34%) | 167 → **83** (-50%) |
| P99 (ns) | 335 → **209** (-38%) | 459 → **209** (-54%) |
| P99.9 (ns) | 503 → **295** (-41%) | 1215 → **335** (-72%) |
| Heap allocations/request | 0.984 → **0.000** | 1.079 → **0.000** |

Baseline = `map/virtual`; optimized = `ladder/static`. Percentages are rounded from raw logs. Zero allocations refers to the measured interval and counted operations in this experiment; it is not a guarantee for arbitrary scale or order flows. Timer resolution, container behavior, and system scheduling can affect nanosecond-level results, so these measurements are not presented as production end-to-end latency.

### 4.3 Ablation Study

| # | Configuration | Tight (M req/s) | Wide (M req/s) | Change |
| --- | --- | ---: | ---: | --- |
| 1 | `map/virtual` | 8.66 | 5.84 | Baseline |
| 2 | `map/static` | 8.76 | 6.67 | Static listener |
| 3 | `ladder-plain/static` | 7.57 | 7.34 | Price ladder + intrusive list |
| 4 | `ladder+pool/static` | 11.92 | 11.24 | Object pool |
| 5 | `ladder+pool+oa/static` | 16.73 | 15.46 | Open-addressing ID index |
| 6 | `ladder/static` | 15.65 | 15.41 | Level bitmap |
| 7 | `ladder/virtual` | 16.09 | 14.94 | Reverse check: virtual listener |

Object pools and open-addressing indexes provide significant gains. The price ladder plus intrusive list combination is more favorable in the dispersed-book scenario. The bitmap did not improve throughput in this experiment, but reduced P99.9 in the Wide profile from 583 ns to 335 ns. Static dispatch gains vary by scenario; the Tight reverse check even produced the opposite result. Therefore, this experiment does not attribute a single difference directly to virtual-call overhead.

All seven configurations produced consistent event checksums within their own profiles (Tight: 2,749,356 events; Wide: 2,712,301 events).

## 5. Correctness and Testing

| Test strategy | Coverage |
| --- | --- |
| Unit tests | Order-book primitives, matching behavior, order types, event order, price bands, and core components. |
| Shared tests | The same order-book / engine tests instantiated with both MapBook and LadderBook. |
| Differential testing | Cross-checks among the reference engine, MapBook, LadderBook, and LadderPlain, including book state and event results. |
| Invariants | FIFO time priority, level aggregate quantities, index/list consistency, best-index/bitmap consistency, and order-quantity conservation. |
| Memory safety | ASan / UBSan; pool free slots are manually poisoned in sanitizer builds to detect use-after-release. |
| Benchmark guard | Consistent event checksums across the same order flow, plus allocation and growth counters. |

## 6. Quick Start

Requirements: C++17-compatible compiler and CMake >= 3.16. GoogleTest is used for tests; CMake attempts to download it if it is not installed locally.

```bash
cd "exchange-engine"

# Debug build & tests
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure

# Run a sample order flow with either implementation
./build/file_driver data/sample_orders.txt
./build/file_driver --book=map data/sample_orders.txt

# Release build for benchmarking
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release
cmake --build build-rel -j

# Reproduce the benchmark configuration
./build-rel/bench_engine --profile tight --orders 1000000 --seed 42 \
  --repeat 5 --warmup 0.1 --variants ablation --engine-clock steady
./build-rel/bench_engine --profile wide --orders 1000000 --seed 42 \
  --repeat 5 --warmup 0.1 --variants ablation --engine-clock steady

# Generate and replay a binary order flow
./build-rel/orderflow_gen --out tight.bin --profile tight --orders 1000000 --seed 42
./build-rel/bench_engine --flow tight.bin --variants all

# Differential testing
./build-rel/fuzz_compare 1 200 20000

# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DLOB_SANITIZE=ON
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure
```

## 7. Project Structure

Paths below are relative to `exchange-engine/`.

```text
include/
  engine/     matching_engine.hpp, requests.hpp, events.hpp, listener.hpp
  book/       map_book.hpp, ladder_book.hpp, order.hpp, price_level.hpp, snapshot.hpp
  core/       intrusive_list.hpp, object_pool.hpp, id_map.hpp, level_bitmap.hpp
  common/     types.hpp, config.hpp, clock.hpp, histogram.hpp, debug.hpp
  flow/       flow_format.hpp, flow_generator.hpp
  driver/     command_runner.hpp
  testing/    reference_engine.hpp, recording_listener.hpp, l2_rebuilder.hpp
src/          MapBook, command runner, and order-flow generator implementations
apps/         file_driver, fuzz_compare, orderflow_gen
bench/        bench_engine, benchmark listeners
tests/        unit tests and shared book / engine tests
data/         sample input and expected output
CMakeLists.txt
```

## 8. Scope and Limitations

- The matching engine is a single-threaded, in-process implementation. It does not include a network gateway, concurrent request queues, persistence, recovery, or production-grade risk controls.
- The price ladder uses a static price band. Memory cost grows in proportion to the configured price range; sparse price spaces require a trade-off between arrays and ordered containers.
- The bitmap is single-level and may still require scanning across multiple integers. Object pools and indexes may grow when they exceed preallocated capacity.
- Experimental results depend on hardware, timer precision, workload distribution, and test environment; remeasure on the target machine.
