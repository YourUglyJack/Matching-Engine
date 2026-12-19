# Low-Latency Limit Order Book & Matching Engine

[中文](README.md) · [English](README_EN.md)

**C++17 · Price–Time Priority · Multi-Symbol · Cache-Aware Data Structures · Benchmark**

一个基于 C++17 的单线程限价订单簿与撮合引擎。支持多交易品种、限价单、市价单、GTC / IOC / FOK、撤单与改单，并通过统一的事件接口输出成交明细、订单执行回报和盘口变化。

项目采用 **机制与策略分离（Mechanism vs. Policy）** 的架构，将订单簿的数据结构与撮合业务规则解耦。实现两种可替换的订单簿：基于 STL 容器的 `MapBook` 和面向低延迟场景的 `LadderBook`，在相同业务逻辑与订单流下进行性能对比和正确性验证。

在本地 Docker Benchmark 中，相比 `MapBook + Virtual Listener` 基线，`LadderBook + Static Listener` 在集中与分散盘口下实现：

| Throughput | P50 Latency | P99 Latency | P99.9 Latency |
| :---: | :---: | :---: | :---: |
| **+81%–164%** | **−34%–50%** | **−38%–54%** | **−41%–72%** |

> 指标为指定订单流下的引擎处理性能，不包含网络传输和请求排队；完整实验条件及原始数据见 [Benchmark](#4-benchmark)。

## 1. Features

- **Matching**：价格优先、同价时间优先（FIFO），以 Maker 的价格成交，支持跨多个价位和多笔订单的部分成交。
- **Order lifecycle**：限价单、市价单、GTC、IOC、FOK；按 Order ID 撤单；同价减量保留时间优先级，改价或增量重新参与撮合。
- **Multi-symbol**：每个品种拥有独立订单簿和 Tick Size、Lot Size、Price Band 配置。
- **Event-driven interface**：同步 Listener 回调，统一输出 `Trade`、`ExecReport`、`BookUpdate`；全局事件序号及请求级时间戳。
- **Low-latency book**：价格阶梯、侵入式链表、对象池、开放寻址索引、非空价位位图、Cache Line 对齐及模板静态分发。
- **Performance & correctness**：固定种子订单流、吞吐量与延迟直方图、消融实验、堆分配/扩容统计、事件校验和、差分测试与 Sanitizer。

## 2. Architecture

撮合引擎接收三类请求，通过统一的 Order Book 原语操作订单簿，再将内部操作结果转换为事件，由 Listener 同步分发给下游处理组件。

<p align="center">
  <img src="docs/architecture.png" alt="Matching engine architecture: requests, engine, order book primitives, listener and three event types" width="720" />
</p>

**Input — 三类请求**

| Request | Description |
| --- | --- |
| `NewOrder` | 提交限价单或市价单，支持 GTC / IOC / FOK（市价单不支持 GTC）。 |
| `CancelOrder` | 根据品种及 Order ID 撤销挂单。 |
| `ModifyOrder` | 修改价格或剩余数量；同价减量保留时间优先级，改价或增量重新参与撮合。 |

**Core — 组件职责**

- `BasicMatchingEngine<Book, Listener>`：品种路由、请求校验、TIF、订单生命周期和事件生成。
- `MapBook` / `LadderBook`：实现相同的订单簿原语，包括 `match()`、`rest()`、`remove()`、`reduce()`、`fillable_qty()` 等，负责价格时间优先撮合及订单簿状态维护。
- `Listener`：同步处理引擎生成的事件，使撮合逻辑与下游处理解耦；支持虚函数和模板静态分发。

`match()` 更新订单簿并产生内部成交结果 `Fill`；Engine 据此生成成交明细、Maker / Taker 执行回报及盘口更新。撤单、原地减量和剩余挂单等操作则根据其他 Book 原语返回的结果生成对应事件，不必经过 `Fill`。

**Output — 三类事件**

| Event | Content | Intended use |
| --- | --- | --- |
| `Trade` | Maker / Taker ID、成交价格、成交数量 | 逐笔成交记录、清算与统计 |
| `ExecReport` | 接受、拒绝、部分成交、全部成交、撤单、改单等订单状态 | 下单方的订单执行回报 |
| `BookUpdate` | 品种、买卖方向、价格及该价位最新聚合挂单量 | 行情发布与盘口重建 |

三类事件共享全局递增序号，同一请求产生的事件使用同一时间戳。当前项目通过同步回调、文本输出、事件记录与校验和等方式处理事件，未实现网络行情广播或实际清算系统。

## 3. Order book design & optimizations

### 3.1 MapBook — reference implementation and baseline

买盘按价格降序排列，卖盘按价格升序排列；每个非空价位维护一个 FIFO 订单队列及缓存的 `total_qty`。订单 ID 索引保存方向、价格和链表迭代器，以快速定位撤单目标。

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

该结构简单且适用于稀疏价格空间，但树节点、链表节点和哈希节点的动态分配，以及节点式访问的 Pointer Chasing，会增加热路径开销。指定价位的树查找为 O(log P)，其中 P 为非空价位数；订单索引平均 O(1)，已知迭代器时链表摘除 O(1)，但整个撤单仍需访问对应价位。

### 3.2 LadderBook — data layout

每个品种的买盘、卖盘分别维护连续的 `Level` 数组、非空价位位图和缓存的 `best` 下标。实际订单节点由 Object Pool 管理，侵入式链表与订单 ID 索引共享节点地址，而不复制订单对象。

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

#### Price Ladder + Best Index

利用固定价格带与离散 Tick Size，将合法价格直接映射为数组下标：

- `index = (price - min_price) / tick_size`
- `price = min_price + index * tick_size`

例如 `min_price = 100`，`tick_size = 1`，卖盘如下：

```text
Price          100   101   102   103   104   105   106   107
Index            0     1     2     3     4     5     6     7
Level         empty empty  FIFO empty empty  FIFO empty  FIFO
Occupancy bit    0     0     1     0     0     1     0     1
                            ^
                          best = 2
```

指定价位定位 O(1)，无需创建或删除树节点。当前最优价可直接读取 `best`；新增更优价位时立即更新它，最优价位清空时寻找下一非空价位。代价是空价位也占用数组空间，并依赖预先配置的价格带。

#### Intrusive List + Object Pool + Cache Line Alignment

```text
Level.orders (non-owning FIFO)
 head ──────> Node A <──────> Node B <──────> Node C <────── tail
                 ^               ^               ^
                 |               |               |
ObjectPool:    [ Node A ][ free ][ Node B ][ Node C ][ free ] ...
OrderIdMap:      id A ──> A       id B ──> B       id C ──> C
```

- `LadderNode` 内嵌 `prev` / `next` 指针，已知节点地址时 O(1) 摘除，无须为链表另行分配节点。
- Object Pool 按 Chunk 分配，使用空闲指针栈 LIFO 复用；扩容新增独立内存块，已有节点地址保持稳定。
- `alignas(64)` 与 `static_assert(sizeof(LadderNode) == 64)` 使订单节点在目标 64-byte cache line 架构上不跨 Cache Line。
- 完全成交或撤单后，先摘除链表及索引，再将节点归还对象池；在归还前保存 `Fill` / `Removed` 所需的数据，避免访问已归还节点。

#### Open-addressing order ID index

`OrderIdMap` 采用开放寻址哈希表，将 `OrderId` 和 `LadderNode*` 直接存储在连续的 Slot 数组中。

```text
Slot index       0        1        2        3        4
             +--------+--------+--------+--------+--------+
             | empty  | id=11  | id=42  | empty  | id=97  |
             |        | ptr A  | ptr B  |        | ptr C  |
             +--------+--------+--------+--------+--------+
                        home=1 -> collision, probe next
```

通过 Fibonacci Hashing 计算初始位置，Linear Probing 处理冲突，Backward-shift Deletion 保持探测链连续而无需 Tombstone。容量为 2 的幂，最大负载因子 50%，按预计挂单规模预分配。

相比节点式哈希表，该设计减少哈希节点的动态分配与指针跳转。Rehash 仅重新放置 ID 和节点指针，不移动实际订单节点；仍应尽量避免测量热路径发生扩容。

#### LevelBitmap — next best price

每个 `uint64_t` 记录 64 个价位的非空状态。低 bit 对应低价，高 bit 对应高价。

```text
Ladder index        0..63            64..127          128..191
Bitmap word         words[0]         words[1]         words[2]
                    000...000        000...000        000...100000
                       skip             skip               CTZ = 5

next non-empty index = 2 * 64 + 5 = 133
```

当价位从空变为非空时置位，从非空变为空时清位。寻找下一最优卖价时向高价方向扫描，使用 CTZ（Count Trailing Zeros）定位最低置位；寻找下一最优买价时反向扫描，使用 `63 - CLZ` 定位最高置位。起点所在的整数使用 Mask 限制搜索范围，零值整数可一次跳过最多 64 个价位。

若价格带包含 N 个价位，单层 Bitmap 的最坏扫描次数为 O(ceil(N / 64)) 个整数，单个整数内定位为 O(1)。这是一项针对稀疏盘口的搜索及尾延迟优化，并不保证所有订单流下吞吐量都提高。

### 3.3 Static polymorphism

```cpp
template <class Book, class Listener = EngineListener>
class BasicMatchingEngine;
```

`Book` 和 `Listener` 作为模板参数，既支持原有虚函数 Listener，也支持无需继承的具体 Listener 类型，使编译器有机会消除虚函数动态分发、内联高频回调。不同组合共用撮合业务逻辑，并用于公平的消融对比。

## 4. Benchmark

### 4.1 Methodology

- 固定随机种子（42），相同订单流回放到不同实现；每种 profile 100 万请求，前 10% 仅预热，剩余请求进入测量。
- 吞吐量采用整段计时，重复五次取中位数；延迟单独回放测量，使用对数-线性 Histogram，避免保存全部样本。
- 逐请求计时在支持的 x86 平台使用 TSC，否则回退到 `steady_clock`；启动时校准并报告计时开销。事件时间戳时钟可独立配置。
- 通过 Benchmark Listener 计算事件校验和，同时统计测量阶段的堆分配调用与对象池、哈希表扩容次数。

### 4.2 Measured results

以下为本地 Docker 环境的实际实验日志：Release 构建，GCC 11.4.0，`--engine-clock steady`，未绑核。Tight / Wide 平均每边分别有约 19 / 587 个非空价位。

| Metric | Tight: Baseline → Optimized | Wide: Baseline → Optimized |
| --- | ---: | ---: |
| Throughput (M req/s) | 8.66 → **15.65** (+81%) | 5.84 → **15.41** (+164%) |
| P50 (ns) | 125 → **83** (−34%) | 167 → **83** (−50%) |
| P99 (ns) | 335 → **209** (−38%) | 459 → **209** (−54%) |
| P99.9 (ns) | 503 → **295** (−41%) | 1215 → **335** (−72%) |
| Heap allocations / request | 0.984 → **0.000** | 1.079 → **0.000** |

Baseline = `map/virtual`；Optimized = `ladder/static`。百分比按原始日志四舍五入。零分配指上述实验中计数的测量阶段，并不保证任意规模、任意订单流均零分配。计时分辨率、容器运行环境及系统调度会影响纳秒级结果；不将这些数据视为生产环境端到端延迟。

### 4.3 Ablation study

| # | Configuration | Tight (M req/s) | Wide (M req/s) | Change |
| --- | --- | ---: | ---: | --- |
| 1 | `map/virtual` | 8.66 | 5.84 | Baseline |
| 2 | `map/static` | 8.76 | 6.67 | Static Listener |
| 3 | `ladder-plain/static` | 7.57 | 7.34 | Price Ladder + Intrusive List |
| 4 | `ladder+pool/static` | 11.92 | 11.24 | Object Pool |
| 5 | `ladder+pool+oa/static` | 16.73 | 15.46 | Open-addressing ID Index |
| 6 | `ladder/static` | 15.65 | 15.41 | LevelBitmap |
| 7 | `ladder/virtual` | 16.09 | 14.94 | Reverse check: Virtual Listener |

实验结果表明，对象池与开放寻址索引带来显著收益；价格阶梯和侵入式链表的组合在分散盘口下更有优势。Bitmap 并未在本次实验中提高吞吐量，但 Wide 场景 P99.9 从 583 ns 降至 335 ns。静态分发的收益随场景变化，Tight 反向对照甚至出现相反结果，因此不将单次差异直接归因于虚调用开销。

全部七种配置在各自 profile 内的事件校验和一致（Tight：2,749,356 个事件；Wide：2,712,301 个事件）。

## 5. Correctness & testing

| Test strategy | Coverage |
| --- | --- |
| Unit tests | 订单簿原语、撮合业务、订单类型、事件顺序、价格带以及 Core 组件。 |
| Shared tests | 相同订单簿 / Engine 测试分别以 MapBook 和 LadderBook 实例化。 |
| Differential testing | 参考实现、MapBook、LadderBook 和 LadderPlain 四方对拍；对照订单簿状态及事件结果。 |
| Invariants | FIFO 时间优先、价位聚合量、索引与链表一致性、最优下标与 Bitmap 一致性、订单数量守恒等。 |
| Memory safety | ASan / UBSan；对象池空闲格子在 ASan 模式下手动毒化，用于检测归还后访问。 |
| Benchmark guard | 相同订单流下事件校验和一致，并记录分配及扩容次数。 |

## 6. Quick start

要求：支持 C++17 的编译器、CMake >= 3.16；测试使用 GoogleTest（若本地未安装，CMake 会尝试下载）。

```bash
cd "exchange-engine"

# Debug build & tests
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure

# Run sample order flow with either implementation
./build/file_driver data/sample_orders.txt
./build/file_driver --book=map data/sample_orders.txt

# Release build for benchmark
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release
cmake --build build-rel -j

# Reproduce the benchmark configuration
./build-rel/bench_engine --profile tight --orders 1000000 --seed 42 \
  --repeat 5 --warmup 0.1 --variants ablation --engine-clock steady
./build-rel/bench_engine --profile wide --orders 1000000 --seed 42 \
  --repeat 5 --warmup 0.1 --variants ablation --engine-clock steady

# Generate & replay a binary order flow
./build-rel/orderflow_gen --out tight.bin --profile tight --orders 1000000 --seed 42
./build-rel/bench_engine --flow tight.bin --variants all

# Differential testing
./build-rel/fuzz_compare 1 200 20000

# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DLOB_SANITIZE=ON
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure
```

## 7. Project structure

以下路径相对于 `exchange-engine/`。

```text
include/
  engine/     matching_engine.hpp, requests.hpp, events.hpp, listener.hpp
  book/       map_book.hpp, ladder_book.hpp, order.hpp, price_level.hpp, snapshot.hpp
  core/       intrusive_list.hpp, object_pool.hpp, id_map.hpp, level_bitmap.hpp
  common/     types.hpp, config.hpp, clock.hpp, histogram.hpp, debug.hpp
  flow/       flow_format.hpp, flow_generator.hpp
  driver/     command_runner.hpp
  testing/    reference_engine.hpp, recording_listener.hpp, l2_rebuilder.hpp
src/          MapBook, command runner, order flow generator implementations
apps/         file_driver, fuzz_compare, orderflow_gen
bench/        bench_engine, benchmark listeners
tests/        unit tests and shared book / engine tests
data/         sample input and expected output
CMakeLists.txt
```

## 8. Scope & limitations

- 撮合引擎为单线程、进程内实现，未包含网络 Gateway、并发请求队列、持久化、故障恢复或生产级风控。
- Price Ladder 使用静态价格带，内存开销与配置的价格范围成正比；价格空间极稀疏时需权衡数组与有序容器。
- Bitmap 为单层结构，跨多个整数仍需要扫描；对象池和索引在超出预分配容量时仍可能扩容。
- 实验结果依赖硬件、计时精度、负载分布与测试环境，应在目标机器上重新测量。
