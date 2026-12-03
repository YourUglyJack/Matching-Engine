// 与 lob-v2 / lob-v3 保持相同文件结构：价位队列独立于订单数据。
#pragma once

#include <list>

#include "lob/book/order.hpp"

namespace lob {

struct PriceLevel {
    std::list<Order> orders;
    Qty total_qty{0}; // for depth of orderbook, cache 值

};

}  // namespace lob

// ===============================
// 同一个价位上的订单如何管理？
// list 双端链表， time priority
// ================================
// 同一个档位的订单，需要有以下操作
// a. 队尾追加新订单
// b. 队首成交后弹出
// c. 撤单，从队列 中间 del
// BTW, 为了 撤单 能够快速 del，引入 index_, index_ 存迭代器，所以 迭代器需要稳定，指针悬空就寄了

// 候选数据结构: vector, deque, list; we choose std::list

// deque, vector 对于 撤单删除不是很友好
// std::list 迭代器稳定，增删其他元素的时候，未被删除的元素的迭代器不会失效
// std::vector / std::deque 插入可能会引起扩容导致 迭代器失效；vector 删除 移动元素，迭代器也有失效风险
