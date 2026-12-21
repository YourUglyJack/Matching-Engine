// 把处理结果封装
// 方便： 可视化结果，打印，测试，后续处理
#pragma once

#include <cstddef> // std::size_t
#include <limits>
#include <ostream>
#include <vector>

#include "book/order.hpp"
#include "common/types.hpp"

namespace lob {

inline constexpr std::size_t kAllLevels = std::numeric_limits<std::size_t>::max();
    
// 订单薄快照 snap，每个价位一行
// print 输出， 单元测试，对拍比较
struct LevelView{
    Price price;
    Qty total_qty;
    std::size_t order_count;
};

inline bool operator==(const LevelView& a, const LevelView& b) {
    return a.price == b.price && a.total_qty == b.total_qty && a.order_count == b.order_count;
}

struct BookSnapshot {
    std::vector<LevelView> bids;
    std::vector<LevelView> asks;
};

inline bool operator==(const BookSnapshot& a, const BookSnapshot& b) {
    return a.asks == b.asks && a.bids == b.bids;
}

inline bool operator!=(const BookSnapshot& a, const BookSnapshot& b) {
    return !(a == b);
}

inline void print_snapshot(std::ostream& os, const BookSnapshot& snap) {
    os << "ASKS:\n";
    for (auto it = snap.asks.rbegin(); it != snap.asks.rend(); ++it) {
        os << "  " << it->price << " : " << it->total_qty << " (" << it->order_count << ")\n";
    }
    os << "BIDS:\n";
    for (const auto& lvl : snap.bids) {
        os << "  " << lvl.price << " : " << lvl.total_qty << " (" << lvl.order_count << ")\n";
    }
}
}
