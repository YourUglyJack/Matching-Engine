#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "book/ladder_book.hpp"
#include "common/clock.hpp"
#include "common/config.hpp"
#include "engine/events.hpp"
#include "engine/listener.hpp"
#include "engine/requests.hpp"

namespace lob {

template<class Book, class Listener = EngineListener>
class BasicMatchingEngine {
public:

    using book_type = Book;
    using listener_type = Listener;

    static constexpr SymbolId kMaxSymbolId = 65535;
    static constexpr std::int64_t kMaxLevels = std::int64_t{1} << 24;

    // 构造函数（复用 common/clock.hpp 里的 ClockFn 与 steady_clock_ns）
    explicit BasicMatchingEngine(Listener& listener, ClockFn clock = &steady_clock_ns)
        :   listener_(listener), 
            clock_(clock) 

            {
            fills_.reserve(64);
            }

    bool add_symbol(const SymbolConfig& cfg, std::size_t expected_orders = 1024) {
        if (cfg.tick_size <= 0 || cfg.lot_size <= 0) return false;
        // 校验价格带：下界非负、上界 >= 下界、下界对齐 tick_size（保证下标计算无余数）
        if (cfg.min_price < 0 || cfg.max_price < cfg.min_price) return false;
        if (cfg.min_price % cfg.tick_size != 0) return false;
        // 防止配置写错（比如 max_price = 10^12）直接把数组撑爆 OOM
        if ((cfg.max_price - cfg.min_price) / cfg.tick_size + 1 > kMaxLevels) return false;
        if (cfg.id > kMaxSymbolId) return false;

        // 按 id 下标动态撑开指针数组；若该 id 已注册过，拒绝重复注册
        if (cfg.id >= symbols_.size()) symbols_.resize(cfg.id + 1);
        if (symbols_[cfg.id]) return false;

        // unique_ptr 持有不可拷贝的 BasicLadderBook，扩容 vector 时只需挪指针！
        symbols_[cfg.id] = std::make_unique<SymbolState>(cfg, expected_orders);
        return true;
    }

    // 处理请求：每个请求只取一次时间戳，std::visit 编译期分发到 3 个 on_request
    void handle(const Request& req) {
        now_ns_ = clock_();
        std::visit([this](const auto& r) { this->on_request(r); }, req);
    }

    const Book* book(SymbolId symbol) const {
        const SymbolState* s = find_symbol(symbol);
        return s ? &s->book : nullptr;
    }

    const SymbolConfig* config(SymbolId symbol) const {
        const SymbolState* s = find_symbol(symbol);
        return s ? &s->cfg : nullptr;
    }

    // 遍历所有已注册品种（bench_engine 统计各品种扩容次数用）
    template <class F>
    void for_each_symbol(F&& f) const {
        for (const auto& s : symbols_) {
            if (s) f(s->cfg, s->book);
        }
    }

    bool check_invariants(std::string* why = nullptr) const {
        for (const auto& s : symbols_) {
            if (s && !s->book.check_invariants(why)) {
                if (why) *why = "symbol " + std::to_string(s->cfg.id) + ": " + *why;
                return false;
            }
        }
        return true;
    }

private:
    struct SymbolState {
        SymbolState(const SymbolConfig& c, std::size_t expected) : cfg(c), book(c, expected) {}
        SymbolConfig cfg;
        Book book;
    };

    SymbolState* find_symbol(SymbolId symbol) {
        return symbol < symbols_.size() ? symbols_[symbol].get() : nullptr;
    }

    const SymbolState* find_symbol(SymbolId symbol) const {
        return symbol < symbols_.size() ? symbols_[symbol].get() : nullptr;
    }

    static bool in_band(const SymbolConfig& cfg, Price p) noexcept {
        return p >= cfg.min_price && p <= cfg.max_price;
    }

    // ===============================
    //           新订单
    // ===============================
    void on_request(const NewOrder& r) {
        SymbolState* s = find_symbol(r.symbol);
        if (!s) return emit_reject(r.symbol, r.id, RejectReason::UnknownSymbol);

        const SymbolConfig& cfg = s->cfg;
        const bool is_market = r.type == OrderType::Market;
        if (is_market && r.tif == TimeInForce::GTC) {
            return emit_reject(r.symbol, r.id, RejectReason::InvalidTif);
        }
        if (r.qty <= 0) return emit_reject(r.symbol, r.id, RejectReason::InvalidQty);
        if (r.qty % cfg.lot_size != 0) return emit_reject(r.symbol, r.id, RejectReason::BadLotSize);
        if (!is_market) {
            if (r.price <= 0) return emit_reject(r.symbol, r.id, RejectReason::InvalidPrice);
            if (r.price % cfg.tick_size != 0) {
                return emit_reject(r.symbol, r.id, RejectReason::BadTickSize);
            }
            if (!in_band(cfg, r.price)) return emit_reject(r.symbol, r.id, RejectReason::PriceOutOfRange);
        }
        if (s->book.contains(r.id)) return emit_reject(r.symbol, r.id, RejectReason::DuplicateId);

        emit_exec(r.symbol, r.id, ExecType::Accepted, 0, 0, r.qty, 0, r.qty);

        const Price limit = !is_market ? r.price : (r.side == Side::Buy ? kMarketBuyLimit : kMarketSellLimit);
        Order taker{r.id, r.side, limit, r.qty, 0, 0};
        execute(*s, taker, r.tif);
    }

    // 撮合 + 按 TIF 处理剩余
    void execute(SymbolState& s, Order& taker, TimeInForce tif) {
        const SymbolId sym = s.cfg.id;
        const Qty order_qty = taker.qty + taker.cum_qty;

        if (tif == TimeInForce::FOK &&
            s.book.fillable_qty(taker.side, taker.price, taker.qty) < taker.qty) {
            return emit_exec(sym, taker.id, ExecType::Canceled, 0, 0, 0, taker.cum_qty, order_qty);
        }

        Qty taker_cum = taker.cum_qty;
        fills_.clear();
        s.book.match(taker, fills_);

        for (const Fill& f : fills_) {
            taker_cum += f.qty;
            const Qty taker_leaves = order_qty - taker_cum;

            const ExecType maker_exec_ty = f.maker_leaves == 0 ? ExecType::Filled : ExecType::PartialFill;
            const ExecType taker_exec_ty = taker_leaves == 0 ? ExecType::Filled : ExecType::PartialFill;

            emit_trade(sym, f.maker_id, taker.id, taker.side, f.price, f.qty);
            emit_exec(sym, f.maker_id, maker_exec_ty, f.price, f.qty, f.maker_leaves, f.maker_cum,
                      f.maker_leaves + f.maker_cum);
            emit_exec(sym, taker.id, taker_exec_ty, f.price, f.qty, taker_leaves, taker_cum,
                      order_qty);
            emit_book(sym, opposite(taker.side), f.price, f.level_total);
        }

        if (taker.qty == 0) return;

        if (tif != TimeInForce::GTC) {
            assert(tif != TimeInForce::FOK && "FOK passed pre-check but did not fully fill");
            return emit_exec(sym, taker.id, ExecType::Canceled, 0, 0, 0, taker.cum_qty, order_qty);
        }

        assert(taker.price != kMarketBuyLimit && taker.price != kMarketSellLimit);
        const Qty total = s.book.rest(taker);
        emit_book(sym, taker.side, taker.price, total);
    }

    // ================================
    // 撤单
    // ================================
    void on_request(const CancelOrder& r) {
        SymbolState* s = find_symbol(r.symbol);
        if (!s) return emit_reject(r.symbol, r.id, RejectReason::UnknownSymbol);

        const auto removed = s->book.remove(r.id);
        if (!removed) return emit_reject(r.symbol, r.id, RejectReason::UnknownOrder);

        const Order& o = removed->order;
        emit_exec(r.symbol, o.id, ExecType::Canceled, 0, 0, 0, o.cum_qty, o.cum_qty + o.qty);
        emit_book(r.symbol, o.side, o.price, removed->level_total);
    }

    // ================================
    // 改单
    // ================================
    void on_request(const ModifyOrder& r) {
        SymbolState* s = find_symbol(r.symbol);
        if (!s) return emit_reject(r.symbol, r.id, RejectReason::UnknownSymbol);
        const SymbolConfig& cfg = s->cfg;

        if (r.new_qty <= 0) return emit_reject(r.symbol, r.id, RejectReason::InvalidQty);
        if (r.new_qty % cfg.lot_size != 0) {
            return emit_reject(r.symbol, r.id, RejectReason::BadLotSize);
        }
        if (r.new_price <= 0) return emit_reject(r.symbol, r.id, RejectReason::InvalidPrice);
        if (r.new_price % cfg.tick_size != 0) {
            return emit_reject(r.symbol, r.id, RejectReason::BadTickSize);
        }
        if (!in_band(cfg, r.new_price)) {
            return emit_reject(r.symbol, r.id, RejectReason::PriceOutOfRange);
        }

        const auto* o = s->book.find(r.id);  // 鸭子类型：兼容 MapBook(Order*) 和 LadderBook(LadderNode*)
        if (!o) return emit_reject(r.symbol, r.id, RejectReason::UnknownOrder);

        // 啥也没变就提交了 -> 拒绝
        if (r.new_price == o->price && r.new_qty == o->qty) {
            return emit_reject(r.symbol, r.id, RejectReason::NoChange);
        }

        // 路径 A：同价减量（保留时间优先级）
        if (r.new_price == o->price && r.new_qty <= o->qty) {
            const Qty cum = o->cum_qty;
            const Side side = o->side;
            const bool changed = r.new_qty != o->qty;
            const Qty total = *s->book.reduce(r.id, r.new_qty);

            emit_exec(r.symbol, r.id, ExecType::Replaced, 0, 0, r.new_qty, cum, cum + r.new_qty);
            if (changed) emit_book(r.symbol, side, r.new_price, total);
            return;
        }

        // 路径 B：撤单重下
        const auto removed = *s->book.remove(r.id);
        const Order& old = removed.order;

        emit_exec(r.symbol, r.id, ExecType::Replaced, 0, 0, r.new_qty, old.cum_qty, old.cum_qty + r.new_qty);
        emit_book(r.symbol, old.side, old.price, removed.level_total);

        Order taker{r.id, old.side, r.new_price, r.new_qty, old.cum_qty, 0};
        execute(*s, taker, TimeInForce::GTC);
    }

    // 事件发射：Listener 为模板参数时编译期直接确定目标并可内联
    void emit_trade(SymbolId sym, OrderId maker, OrderId taker, Side aggressor, Price px, Qty q) {
        listener_.on_trade(Trade{next_event_seq_++, now_ns_, sym, maker, taker, aggressor, px, q});
    }
    void emit_exec(SymbolId sym, OrderId id, ExecType type, Price last_px, Qty last_qty, Qty leaves,
                   Qty cum, Qty order_qty) {
        listener_.on_exec(ExecReport{next_event_seq_++, now_ns_, id, sym, type, RejectReason::None,
                                     last_px, last_qty, leaves, cum, order_qty});
    }
    void emit_reject(SymbolId sym, OrderId id, RejectReason reason) {
        listener_.on_exec(ExecReport{next_event_seq_++, now_ns_, id, sym, ExecType::Rejected,
                                     reason, 0, 0, 0, 0, 0});
    }
    void emit_book(SymbolId sym, Side side, Price px, Qty new_total) {
        listener_.on_book(BookUpdate{next_event_seq_++, now_ns_, sym, side, px, new_total});
    }

    std::vector<std::unique_ptr<SymbolState>> symbols_;  // 下标 = SymbolId，O(1) 路由
    Listener& listener_;
    ClockFn clock_;
    std::uint64_t next_event_seq_ = 1;
    std::uint64_t now_ns_ = 0;
    std::vector<Fill> fills_;
};

using MatchingEngine = BasicMatchingEngine<LadderBook, EngineListener>;

}  // namespace lob
