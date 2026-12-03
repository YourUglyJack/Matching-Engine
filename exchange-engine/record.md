### 1. V1

- Limit Order，单品种，纯调用函数
- `book.add()` 包办所有: 撮合, 挂单, 返回结果
- 数据结构:  map + list + unordered_map

### 2. V2

数据结构和核心算法并未改变，订单薄操作被拆成原语，新增 `Engine`，负责业务规则，并把结果以事件流的形式输出

- 新增 Market 订单类型，以及 IOC、FOK 有效方式
  - Limit：GTC、IOC、FOK
  - Market：IOC、FOK
- 新增 改单, 减量保持位置, 加量 or 改价格 重新排队
- 多品种 OrderBook，路由
- 新增 事件框架
- 将 `add` 拆成 原语(基础操作)  `match`, `rest`, `remove`, `reduce`, `fillable_qty`

#### 2.1 问题

- Q1: 多品种，订单簿用什么做 key？
uint32_t, 每个 req 进来，第一步都是 找到 对应 订单簿的入口，所以 是热路径，经常访问
如果用 string 做 key，每次查找 都要遍历整个 string 算 hash、逐字符比较，string 还占用 32 bytes 设计 堆分配
如果用 uint32_t， hash 只是 一次取模，比较也只需要一条指令
