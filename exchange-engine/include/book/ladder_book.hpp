#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

#include "book/order.hpp"
#include "book/snapshot.hpp"
#include "common/config.hpp"
#include "common/types.hpp"
#include "core/id_map.hpp"
#include "core/intrusive_list.hpp"
#include "core/level_bitmap.hpp"
#include "core/object_pool.hpp"

namespace lob {

// 不 align 的话，57B，加载cache line 会有下一个 LadderNode的信息，导致访问一个node垮了两个cacheline，两次内存访问
// 对齐后保证，访问内存一次就可以完整拿到所有信息
struct alignas(64) LadderNode {
    LadderNode* prev;   // 8B：侵入式链表前驱指针（嵌在自己体内，省掉 std::list 外壳）
    LadderNode* next;   // 8B：侵入式链表后继指针
    OrderId id;         // 8B
    Price price;        // 8B
    Qty qty;            // 8B：剩余未成交量
    Qty cum_qty;        // 8B：累计已成交量
    std::uint64_t seq;  // 8B：时间优先序号
    Side side;          // 1B（+ 末尾 7B 对齐填充 = 刚好 64B）
};
static_assert(sizeof(LadderNode) == 64, "LadderNode should be exactly one cache line");

// 模版开关，可以消融加入不同优化
// 内存分配方式: 对象池 or 堆分配
// 索引数据结构: OrderIdMap or unordered_map
// 是否打开价格位图: levelbitmap 防止 linear scan 太多
template<class Alloc=ObjectPool<LadderNode>, class Index = OrderIdMap<LadderNode>, bool kBitmap = true>
class BasicLadderBook {
public:
    struct Removed {
        Order order;
        Qty level_total;
    };

    BasicLadderBook() : BasicLadderBook(SymbolConfig{}) {}

    explicit BasicLadderBook(const SymbolConfig& cfg, std::size_t expected_orders = 1024) 
        : min_price_(cfg.min_price),
          max_price_(cfg.max_price),
          tick_(cfg.tick_size),
          levels_((cfg.max_price - cfg.min_price) / cfg.tick_size + 1),
          bids_(static_cast<std::size_t>(levels_)),
          asks_(static_cast<std::size_t>(levels_)),
          pool_(expected_orders),
          index_(expected_orders) 
          {
            assert(cfg.tick_size > 0 && cfg.min_price % cfg.tick_size == 0 && cfg.max_price >= cfg.min_price);          
          }

    // 析构必须逐个 release 剩余挂单：防止消融实验换成 HeapAlloc 时内存泄漏！
    ~BasicLadderBook() {
        for (BookSide* s : {&bids_, &asks_}) {
            for (std::int64_t i = s->best; i >= 0;) {
                Level& lvl = s->levels[static_cast<std::size_t>(i)];
                while (!lvl.orders.empty()) pool_.release(lvl.orders.pop_front());
                i = next_worse(s == &bids_ ? Side::Buy : Side::Sell, *s, i);
            }
        }
    }

    // 内部全是裸指针，严禁拷贝（防止 Double Free）
    BasicLadderBook(const BasicLadderBook&) = delete;
    BasicLadderBook& operator=(const BasicLadderBook&) = delete;

    // 挂单
    Qty rest(const Order& o) {
        assert(in_band(o.price));
        // 1. cal index
        const std::int64_t i = index_of(o.price);
        // 2. get obj from obj_pool
        LadderNode* n = pool_.acquire();
        *n = LadderNode{
            nullptr,
            nullptr,
            o.id,
            o.price,
            o.qty,
            o.cum_qty,
            next_seq_++,
            o.side
        };

        // 3. push to list and add to index
        BookSide& s = side_of(o.side);
        // 每个 level 都是一个 侵入式链表 + 总 qty 的 struct
        Level& price_level = s.levels[static_cast<std::size_t>(i)];
        const bool was_empty = price_level.orders.empty();

        price_level.orders.push_back(n);
        price_level.total_qty += o.qty;
        index_.insert(o.id, n);

        if (was_empty) on_level_filled(o.side, s, i);
        return price_level.total_qty;
    }

    // 撤单
    std::optional<Removed> remove(OrderId id) {
        LadderNode* n = index_.find(id);
        if (!n) return std::nullopt;

        const Order removed{n->id, n->side, n->price, n->qty, n->cum_qty, n->seq};
        const std::int64_t i = index_of(n->price);
        BookSide& s = side_of(n->side);
        Level& price_level = s.levels[static_cast<std::size_t>(i)];

        // 摘下 node
        price_level.orders.unlink(n); 
        price_level.total_qty -= n->qty;
        const Qty total = price_level.total_qty;

        index_.erase(id);
        pool_.release(n);

        if(price_level.orders.empty()) {
            on_level_emptied(removed.side, s, i);
        }

        return Removed{removed, total};
    }

    // modify
    std::optional<Qty> reduce(OrderId id, Qty new_qty) {
        LadderNode* n = index_.find(id);
        if (!n) return std::nullopt;

        assert(new_qty > 0 && new_qty <= n->qty);

        Level& price_level = side_of(n->side).levels[static_cast<std::size_t>(index_of(n->price))];
        price_level.total_qty -= (n->qty - new_qty);
        n->qty = new_qty;
        return price_level.total_qty;
    }

    // match
    void match(Order& taker, std::vector<Fill>& out) {
        if (taker.side == Side::Buy) {
            match_impl<Side::Buy>(taker, out);
        } else {
            match_impl<Side::Sell>(taker, out);
        }
    }

    // ---- 只读查询（与 MapBook 接口完全对齐）----
    // FOK 预试探：估算对手盘有多少可成交量（>= need 立即提前终止！）
    Qty fillable_qty(Side taker_side, Price limit, Qty need) const {
        const Side maker_side = opposite(taker_side);
        const BookSide& s = side_of(maker_side);
        Qty sum = 0;
        for (std::int64_t i = s.best; i >= 0; i = next_worse(maker_side, s, i)) {
            if (!crosses(taker_side, limit, price_of(i))) break;
            sum += s.levels[static_cast<std::size_t>(i)].total_qty;
            if (sum >= need) break;
        }
        return sum;
    }

    const LadderNode* find(OrderId id) const { return index_.find(id); }
    bool contains(OrderId id) const { return index_.find(id) != nullptr; }
    std::size_t order_count() const noexcept { return index_.size(); }

    std::optional<Price> best_bid() const {
        if (bids_.best < 0) return std::nullopt;
        return price_of(bids_.best);
    }
    
    std::optional<Price> best_ask() const {
        if (asks_.best < 0) return std::nullopt;
        return price_of(asks_.best);
    }

    BookSnapshot snapshot(std::size_t depth = kAllLevels) const {
        return BookSnapshot{collect(Side::Buy, depth), collect(Side::Sell, depth)};
    }
    void print(std::ostream& os, std::size_t depth = kAllLevels) const {
        print_snapshot(os, snapshot(depth));
    }

    bool check_invariants(std::string* why = nullptr) const {
        std::size_t orders = 0;
        if (!check_side(Side::Buy, orders, why)) return false;
        if (!check_side(Side::Sell, orders, why)) return false;
        if (orders != index_.size()) return fail(why, "[I6] index size != orders in book");
        if (pool_.live() != orders) return fail(why, "[L4] pool live count != orders in book");
        if (bids_.best >= 0 && asks_.best >= 0 && price_of(bids_.best) >= price_of(asks_.best)) {
            return fail(why, "[I7] crossed book");
        }
        return true;
    }

    // 运行期统计：给 bench_engine 验证“测量期间 0 扩容”
    std::size_t pool_grow_count() const noexcept { return pool_.grow_count(); }
    std::size_t index_rehash_count() const noexcept { return index_.rehash_count(); }
    std::int64_t level_count() const noexcept { return levels_; }

private:
    // 价格档位: 侵入式链表 + 该价格档位总订单数
    struct Level {
        IntrusiveList<LadderNode> orders;
        Qty total_qty = 0;
    };

    // 买盘/卖盘：阶梯数组 + 可选位图 + 缓存的最优价格的index
    struct BookSide {
        explicit BookSide(std::size_t n) : levels(n), bits(kBitmap ? n : 0) {}
        std::vector<Level> levels;
        LevelBitmap bits;
        std::int64_t best = -1; // 买盘存最大非空下标，卖盘存最小非空下标；-1 表示空盘
    };

    // price -> index
    std::int64_t index_of(Price p) const noexcept {
        assert(in_band(p) && (p - min_price_) % tick_ == 0);
        const Price off = p - min_price_;
        return tick_ == 1 ? off : off / tick_;
    }

    // index -> price
    Price price_of(std::int64_t i) const noexcept {
        return min_price_ + i * tick_;
    }

    // 必须在价格带内
    bool in_band(Price p) const noexcept {
        return p >= min_price_ && p <= max_price_;
    }

    // 根据 side 取 买盘 or 卖盘
    BookSide& side_of(Side s) noexcept {
        return s == Side::Buy ? bids_ : asks_;
    }

    // 只读 版本
    const BookSide& side_of(Side s) const noexcept {
        return s == Side::Buy ? bids_ : asks_;
    }

    // 价格是否有交叉
    static bool crosses(Side taker_side, Price taker_price, Price level_price) noexcept {
        return taker_side == Side::Buy ? taker_price >= level_price : taker_price <= level_price;
    }

    // find next best price
    // 买: 价格越低越差，往左边找，last_bids_ = 100, 下一次找 往左边，因为如果右边有，就说明有比100更大的数，那么100就不会是 best_bids_了
    // 卖: 价格越高越差，往右边找
    std::int64_t next_worse(Side s, const BookSide& bs, std::int64_t from) const noexcept {
        // 编译器就可以决定，留那一个分支，不需要每次使用都判断
        if constexpr (kBitmap) {
            return s == Side::Buy ? bs.bits.find_prev(from - 1) : bs.bits.find_next(from + 1);
        } else {
            // 没开 bitmap，对 数组 linear scan
            if (s == Side::Buy) {
                for (std::int64_t i = from - 1; i >= 0; --i) {
                    if (!bs.levels[static_cast<std::size_t>(i)].orders.empty()) return i;
                } 
            } else {
                for (std::int64_t i = from + 1; i < levels_; ++i) {
                    if(!bs.levels[static_cast<std::size_t>(i)].orders.empty()) return i;
                }
            }
            return -1;
        }
    }

    // 价位从 空 → 非空：位图标 1，并检查它有没有刷新买一/卖一（best）
    void on_level_filled(Side s, BookSide& bs, std::int64_t i) noexcept {
        if constexpr (kBitmap) bs.bits.set(static_cast<std::size_t>(i));
        // 空盘(best < 0)一定刷新；买盘越大越好(i > best)；卖盘越小越好(i < best)
        const bool better = bs.best < 0 || (s == Side::Buy ? i > bs.best : i < bs.best);
        if (better) bs.best = i;
    }

    // 价位从 非空 → 空：位图清 0；如果它刚好是当前最优价(best)，立刻找下一档接班！
    void on_level_emptied(Side s, BookSide& bs, std::int64_t i) noexcept {
        if constexpr (kBitmap) bs.bits.clear(static_cast<std::size_t>(i));
        if (i == bs.best) bs.best = next_worse(s, bs, i);
    }

    template<Side TakerSide>
    void match_impl(Order& taker, std::vector<Fill>& out) {
        // 取对手盘
        constexpr Side kMaker = (TakerSide == Side::Buy) ? Side::Sell : Side::Buy;
        BookSide& opp = side_of(kMaker);

        // 开始撮合，只要 taker没吃饱 && 对手盘不为空
        while (taker.qty > 0 && opp.best >= 0) {
            const std::int64_t i = opp.best;
            const Price level_price = price_of(i);

            // 价格是否交叉
            if (!crosses(TakerSide, taker.price, level_price)) break;

            // 价格档位
            Level& price_level = opp.levels[static_cast<std::size_t>(i)];
            while (taker.qty > 0 && !price_level.orders.empty()) {
                LadderNode* m = price_level.orders.front();

                const Qty fill = std::min(m->qty, taker.qty);

                taker.qty -= fill;
                taker.cum_qty += fill;
                m->qty -= fill;
                m->cum_qty += fill;
                price_level.total_qty -= fill;

                // 撮合结果
                out.push_back(Fill{
                    m->id,
                    level_price,
                    fill,
                    m->qty, // 剩余量
                    m->cum_qty, // 累计成交数量
                    price_level.total_qty
                });
                
                // 这个挂单是否被吃完了
                if (m->qty == 0) {
                    price_level.orders.pop_front();
                    index_.erase(m->id);
                    pool_.release(m);
                }
            }

            // 整个档位被taker完了，清理位图并寻找下一个最优价格
            if (price_level.orders.empty()) on_level_emptied(kMaker, opp, i);
        }
    }

    std::vector<LevelView> collect(Side s, std::size_t depth) const {
        const BookSide& bs = side_of(s);
        std::vector<LevelView> out;
        for (std::int64_t i = bs.best; i >= 0 && out.size() < depth; i = next_worse(s, bs, i)) {
            const Level& lvl = bs.levels[static_cast<std::size_t>(i)];
            out.push_back(LevelView{price_of(i), lvl.total_qty, lvl.orders.size()});
        }
        return out;
    }

    static bool fail(std::string* why, const std::string& msg) {
        if (why) *why = msg;
        return false;
    }

    bool check_side(Side side, std::size_t& orders, std::string* why) const {
        const BookSide& bs = side_of(side);
        auto where = [&](std::int64_t i) {
            return std::string(to_string(side)) + " level " + std::to_string(price_of(i));
        };
        std::int64_t best = -1;
        for (std::int64_t i = 0; i < levels_; ++i) {
            const Level& lvl = bs.levels[static_cast<std::size_t>(i)];
            if constexpr (kBitmap) {
                if (bs.bits.test(static_cast<std::size_t>(i)) == lvl.orders.empty()) {
                    return fail(why, "[L2] bitmap mismatch at " + where(i));
                }
            }
            if (lvl.orders.empty()) {
                if (lvl.total_qty != 0) return fail(why, "[I3] empty level with qty at " + where(i));
                continue;
            }
            if (side == Side::Buy) {
                best = i;
            } else if (best < 0) {
                best = i;
            }
            const Price px = price_of(i);
            Qty sum = 0;
            std::uint32_t count = 0;
            const LadderNode* prev = nullptr;
            for (const LadderNode* n = lvl.orders.front(); n; n = n->next) {
                if (n->prev != prev) return fail(why, "[L3] broken prev link at " + where(i));
                if (n->qty <= 0) return fail(why, "[I2] non-positive qty at " + where(i));
                if (n->cum_qty < 0) return fail(why, "[I8] negative cum_qty at " + where(i));
                if (n->side != side || n->price != px) return fail(why, "[I4] misplaced at " + where(i));
                if (prev && n->seq <= prev->seq) return fail(why, "[I5] FIFO broken at " + where(i));
                if (index_.find(n->id) != n) return fail(why, "[I6] index mismatch at " + where(i));
                sum += n->qty;
                prev = n;
                if (++count > lvl.orders.size()) return fail(why, "[L3] list longer than size");
            }
            if (prev != lvl.orders.back()) return fail(why, "[L3] tail mismatch at " + where(i));
            if (count != lvl.orders.size()) return fail(why, "[L3] size mismatch at " + where(i));
            if (sum != lvl.total_qty) return fail(why, "[I3] total_qty mismatch at " + where(i));
            orders += count;
        }
        if (best != bs.best) return fail(why, "[L1] stale best index");
        return true;
    }

    Price min_price_;
    Price max_price_;
    Price tick_;
    std::int64_t levels_; // 价格带总格数 = (max_price - min_price) / tick + 1
    BookSide bids_;
    BookSide asks_;
    Alloc pool_;
    Index index_;
    std::uint64_t next_seq_ = 0;
};

using LadderBook = BasicLadderBook<>;
}