#pragma once

#include <cstdint>
#include <cstring>      // 后面 read_flow 比对 magic 魔数要用 std::memcmp
#include <fstream>      // 二进制文件读写 ifstream / ofstream
#include <ostream>
#include <string>
#include <type_traits>  // std::is_trivially_copyable_v 编译期检查
#include <variant>
#include <vector>

#include "engine/requests.hpp"  

namespace lob {

enum class FlowKind : std::uint8_t {
    New = 0,
    Cancel = 1,
    Modify = 2,
};

// 结构体内存对齐
// 正好 半个 cache line
struct FlowRecord {
    FlowKind kind;    // 1B (offset 0)
    Side side;        // 1B (offset 1)
    OrderType type;   // 1B (offset 2)
    TimeInForce tif;  // 1B (offset 3)
    SymbolId symbol;  // 4B (offset 4)
    OrderId id;       // 8B (offset 8)
    Price price;      // 8B (offset 16) New: 限价; Modify: new_price
    Qty qty;          // 8B (offset 24) New: 数量; Modify: new_qty
};

static_assert(sizeof(FlowRecord)==32, "FlowRecord must stay 32 bytes");
// is_trivially_copyable_v 只要结构体没有虚函数没有堆管理的东西，就可以直接整片write，很快
static_assert(std::is_trivially_copyable_v<FlowRecord>);

// 二进制文件头：记录元信息和峰值挂单数（给 benchmark 预分配用）
struct FlowHeader {
    char magic[8] = {'L', 'O', 'B', 'F', 'L', 'O', 'W', '\0'};  // 文件魔数，防止误读别的文件
    std::uint32_t version = 1;       // 格式版本号
    std::uint32_t num_symbols = 1;   // 品种数量（id 为 1..num_symbols）
    std::uint64_t count = 0;         // 后面跟着多少条 FlowRecord
    std::uint64_t seed = 0;          // 生成时用的随机种子
    std::uint64_t peak_resting = 0;  // 峰值挂单数 -> benchmark 按此一次性预分配，热路径 0 扩容！
    Price tick_size = 1;
    Qty lot_size = 1;
    Price min_price = 0;
    Price max_price = 0;
};
static_assert(std::is_trivially_copyable_v<FlowHeader>);

// record -> req
inline Request to_request(const FlowRecord& r) {
    switch (r.kind)
    {
    case FlowKind::New:
        return NewOrder{
            r.id,
            r.symbol,
            r.side,
            r.type,
            r.tif,
            r.price,
            r.qty
        };
    case FlowKind::Cancel:
        return CancelOrder{
            r.id,
            r.symbol
        };
    case FlowKind::Modify:
        break;
    }
    return ModifyOrder{r.id, r.symbol, r.price, r.qty};
}

inline FlowRecord to_record(const Request& req) {
    FlowRecord r{}; // 初始化，避免初始随机的脏数据
    if (const auto* n = std::get_if<NewOrder>(&req)) {
        // get_if 需要指针，不是就返回 nullptr
        r = FlowRecord{
            FlowKind::New,
            n->side,
            n->type,
            n->tif,
            n->symbol,
            n->id,
            n->price,
            n->qty
        };
    } else if (const auto* c = std::get_if<CancelOrder>(&req)) {
        r.kind = FlowKind::Cancel;
        r.symbol = c->symbol;
        r.id = c->id;
    } else {
        const auto& m = std::get<ModifyOrder>(req);
        r.kind = FlowKind::Modify;
        r.symbol = m.symbol;
        r.id = m.id;
        r.price = m.new_price;
        r.qty = m.new_qty;
    }

    return r;
}

// ┌──────────────────┬────────────┬────────────┬─────┬────────────────┐
// │ FlowHeader (1个) │ Record #0  │ Record #1  │ ... │ Record #999999 │
// │  (整箱快递面单)   │  (32 字节)  │  (32 字节)  │     │    (32 字节)   │
// └──────────────────┴────────────┴────────────┴─────┴────────────────┘

// 把订单流整块写成二进制文件：[FlowHeader][FlowRecord × N]
inline bool write_flow(const std::string& path, const FlowHeader& h, const std::vector<FlowRecord>& recs) {
    std::ofstream f(path, std::ios::binary);  // 必须指定 binary 二进制模式
    if (!f) return false;

    FlowHeader hh = h;
    hh.count = recs.size();  // 保证文件头里的条数和实际写入的 vector 大小严格一致

    // 1. 写文件头（把对象地址强转成字节流指针 const char*）
    f.write(reinterpret_cast<const char*>(&hh), sizeof(hh));
    // 2. 一次性把整个 vector 底层连续内存（32 * N 字节）整块写出
    f.write(reinterpret_cast<const char*>(recs.data()),
            static_cast<std::streamsize>(recs.size() * sizeof(FlowRecord)));
    return static_cast<bool>(f);  // 检查写入全程有没有出错（如磁盘满）
}

// 从二进制文件一次性读回内存
inline bool read_flow(const std::string& path, FlowHeader& h, std::vector<FlowRecord>& recs) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;

    // 1. 先读文件头
    f.read(reinterpret_cast<char*>(&h), sizeof(h));
    // 2. 校验魔数 "LOBFLOW\0" 和版本号，防止误读别的文件导致下面 resize 申请天文数字内存！
    if (!f || std::memcmp(h.magic, FlowHeader{}.magic, sizeof(h.magic)) != 0 || h.version != 1) {
        return false;
    }

    // 3. 一次性开好准确大小，把所有 FlowRecord 整块读进 vector
    recs.resize(h.count);
    f.read(reinterpret_cast<char*>(recs.data()),
           static_cast<std::streamsize>(recs.size() * sizeof(FlowRecord)));
    return static_cast<bool>(f);
}
}

