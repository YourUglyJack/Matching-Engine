#include "flow/flow_generator.hpp"

#include <algorithm>
#include <cmath>   // std::sqrt / std::log / std::sin / std::cos / std::fabs / std::llround
#include <random>  // 只用标准锁死序列的 std::mt19937_64

#include "engine/matching_engine.hpp"

namespace lob {

// 根据档位名设置价格离散度：tight=集中(5 tick)，wide=稀疏(300 tick)
bool apply_profile(FlowConfig& cfg, const std::string& profile) {
    if (profile == "tight") {
        // 紧凑，流动性强，几乎没有价格空档
        cfg.price_stddev_ticks = 5.0; // std = 5
        return true;
    }
    if (profile == "wide") {
        // 稀疏，剧烈抖动的行情，价格档位之间的 gap 很大
        // 档位多，map 红黑树变深，撤单和挂单的压力都很大。。。
        cfg.price_stddev_ticks = 300.0; // std = 300
        return true;
    }
    return false;
}

namespace {  // 匿名命名空间：里面的辅助类只在当前 .cpp 文件内部可见，不污染全局

// 造数据阶段不需要真实时间戳，所以造一个空时间
std::uint64_t zero_clock() { return 0; }

// 陪练引擎的回调：只需要顺手数一下总共造出了多少笔成交（trades）
struct GenListener {
    std::size_t trades = 0;
    void on_trade(const Trade&) { ++trades; }
    void on_exec(const ExecReport&) {}
    void on_book(const BookUpdate&) {}
};

// 跨平台 100% 可复现的随机数工具（不用标准库的 distribution）
class Rng {
public:
    explicit Rng(std::uint64_t seed) : g_(seed) {}

    // 直接吐一个 64 位无符号随机整数
    std::uint64_t next() { return g_(); }

    // 生成 [0, 1) 均匀小数：
    // double 有效精度正好 53 位 -> 把 64 位随机整数右移 11 位留下高 53 位，再乘以 2^(-53)
    // （0x1.0p-53 是 C++ 十六进制浮点字面量，意思就是精确的 2 的 -53 次方）
    double uniform() { return static_cast<double>(g_() >> 11) * 0x1.0p-53; }

    // 生成 [lo, hi] 闭区间内的随机整数
    std::int64_t range(std::int64_t lo, std::int64_t hi) {
        return lo + static_cast<std::int64_t>(g_() % static_cast<std::uint64_t>(hi - lo + 1));
    }

    // 标准正态分布 N(0, 1) —— 手写 Box-Muller 变换（跨编译器完全一致）
    // 数学性质：吃 2 个 [0,1) 均匀随机数 u1、u2，一次能同时变出 2 个独立正态随机数！
    double normal() {
        if (has_spare_) {  // 如果上次算出来的“买一送一”备胎还在，直接拿来用，省一次开方和三角函数！
            has_spare_ = false;
            return spare_;
        }
        double u1 = uniform();
        while (u1 <= 0.0) u1 = uniform();  // 防止 u1 == 0 导致下面 std::log(0) 变成负无穷！
        const double u2 = uniform();

        const double r = std::sqrt(-2.0 * std::log(u1));
        const double theta = 2.0 * 3.14159265358979323846 * u2;
        spare_ = r * std::sin(theta);  // 存下第 2 个结果当备胎
        has_spare_ = true;
        return r * std::cos(theta);    // 返回第 1 个结果
    }

private:
    std::mt19937_64 g_;     // 梅森旋转引擎（C++ 标准严格规定了它的每一步输出）
    double spare_ = 0;      // Box-Muller 存起来的第二个正态随机数
    bool has_spare_ = false;
};

// （下一块 F-6 写 Generator 类的核心灵魂：pick_live 懒清理 + fill_ratio 负反馈 + 围绕中间价造价格）

class Generator {
public:
    explicit Generator(const FlowConfig& cfg)
        : cfg_(cfg), rng_(cfg.seed), engine_(listener_, &zero_clock), live_(cfg.num_symbols + 1) {
        sym_cfg_.tick_size = 1;
        sym_cfg_.lot_size = 1;
        sym_cfg_.min_price = std::max<Price>(0, cfg.mid - cfg.band_ticks);
        sym_cfg_.max_price = cfg.mid + cfg.band_ticks;
        for (SymbolId s = 1; s <= cfg.num_symbols; ++s) {
            sym_cfg_.id = s;
            engine_.add_symbol(sym_cfg_, cfg.target_resting * 2);
        }
    }

    std::vector<FlowRecord> run(FlowHeader& h, FlowStats& st) {
        std::vector<FlowRecord> out;
        out.reserve(cfg_.num_requests);
        double level_samples = 0;
        std::size_t n_samples = 0;

        for (std::size_t i = 0; i < cfg_.num_requests; ++i) {
            const SymbolId sym = static_cast<SymbolId>(rng_.range(1, cfg_.num_symbols));
            const Request req = make_request(sym, st);
            engine_.handle(req);       // 喂给陪练引擎更新盘口，好让下一条请求“看得见”最新状态
            after_handle(sym, req);    // 若新单真的挂进了盘口，记进 live_ 列表供后续撤/改单抽样
            out.push_back(to_record(req));

            const std::size_t resting = total_resting();
            st.peak_resting = std::max(st.peak_resting, resting);
            if (i % 1000 == 0) {  // 每 1000 步抽样统计一次每边平均非空价位数
                const auto snap = engine_.book(sym)->snapshot();
                level_samples += static_cast<double>(snap.bids.size() + snap.asks.size()) / 2.0;
                ++n_samples;
            }
        }
        st.trades = listener_.trades;
        st.final_resting = total_resting();
        st.avg_levels_per_side = n_samples ? level_samples / static_cast<double>(n_samples) : 0;

        h = FlowHeader{};
        h.num_symbols = cfg_.num_symbols;
        h.count = out.size();
        h.seed = cfg_.seed;
        h.peak_resting = st.peak_resting;
        h.tick_size = sym_cfg_.tick_size;
        h.lot_size = sym_cfg_.lot_size;
        h.min_price = sym_cfg_.min_price;
        h.max_price = sym_cfg_.max_price;
        return out;
    }

private:
    using Engine = BasicMatchingEngine<LadderBook, GenListener>;

    std::size_t total_resting() const {
        std::size_t n = 0;
        for (SymbolId s = 1; s <= cfg_.num_symbols; ++s) n += engine_.book(s)->order_count();
        return n;
    }

    // 从 live_ 列表里随机挑一张“确实还挂在盘口上”的订单
    bool pick_live(SymbolId sym, OrderId& id, std::size_t& slot) {
        auto& lv = live_[sym];
        // 尝试16次，如果16次 pick到的都是 死了的单，就 false
        for (int tries = 0; tries < 16 && !lv.empty(); ++tries) {
            slot = static_cast<std::size_t>(rng_.next() % lv.size());
            if (engine_.book(sym)->contains(lv[slot])) {  // 问陪练引擎：这张单还活着吗？
                id = lv[slot];
                return true;
            }
            // 已经成交或撤掉了 -> O(1) swap-and-pop：拿队尾填坑，再删队尾（数组无序，完全安全！）
            lv[slot] = lv.back();
            lv.pop_back();
        }
        return false;
    }

    // 决定下一步发什么请求（New / Cancel / Modify），靠 fill_ratio 负反馈维持稳态挂单数！
    Request make_request(SymbolId sym, FlowStats& st) {
        const double resting = static_cast<double>(engine_.book(sym)->order_count());
        const double fill_ratio = resting / static_cast<double>(cfg_.target_resting);

        // 核心负反馈：挂单 > 5000 时 fill_ratio > 1 -> 撤单权重变大（最高 3 倍）把挂单拉回来；
        //           挂单 < 5000 时 fill_ratio < 1 -> 撤单权重变小，让新单把盘口补起来；
        //           盘口全空（resting == 0）时，撤单和改单权重都是 0，强制发新单！
        const double w_new = cfg_.p_new;
        const double w_cancel = resting > 0 ? cfg_.p_cancel * std::min(3.0, fill_ratio) : 0.0;
        const double w_modify = resting > 0 ? cfg_.p_modify : 0.0;

        // 按三个权重切分 [0, w_new + w_cancel + w_modify) 区间，掷骰子落进哪段就造哪种单
        const double u = rng_.uniform() * (w_new + w_cancel + w_modify);

        OrderId id = 0;
        std::size_t slot = 0;
        if (u >= w_new && u < w_new + w_cancel && pick_live(sym, id, slot)) {
            ++st.cancels;
            return CancelOrder{id, sym};
        }
        if (u >= w_new + w_cancel && pick_live(sym, id, slot)) {
            ++st.modifies;
            return make_modify(sym, id);
        }
        ++st.news;
        return make_new(sym, st);
    }

    // 获取当前实时中间价（向下取整）：两边都有单取均值；只有一边贴着它；空簿用初始价
    Price mid_floor(SymbolId sym) const {
        const auto* b = engine_.book(sym);
        const auto bid = b->best_bid();
        const auto ask = b->best_ask();
        if (bid && ask) return (*bid + *ask) / 2;
        if (bid) return *bid;
        if (ask) return *ask - 1;
        return cfg_.mid;
    }

    // 把价格夹在合法价格带 [max(1, min_price), max_price] 里，防止极端正态采样被价格带拒单
    Price clamp_price(Price p) const {
        return std::clamp<Price>(p, std::max<Price>(1, sym_cfg_.min_price), sym_cfg_.max_price);
    }

    Qty random_qty() { return rng_.range(cfg_.qty_min, cfg_.qty_max); }

    // 构造一笔新单（涵盖 Market / IOC / FOK / GTC，以及 15% 主动吃单 + 85% 被动挂单）
    Request make_new(SymbolId sym, FlowStats& st) {
        const OrderId id = next_id_++;
        const Side side = (rng_.next() & 1) ? Side::Buy : Side::Sell;  // 最低位 0/1 等概率选买卖
        const Qty qty = random_qty();

        // 1. 按配置比例挑单型：3% 市价、5% 限价 IOC、2% 限价 FOK、90% 限价 GTC
        const double t = rng_.uniform();
        if (t < cfg_.p_market) {
            ++st.markets;
            return NewOrder{id, sym, side, OrderType::Market, TimeInForce::IOC, 0, qty};
        }
        TimeInForce tif = TimeInForce::GTC;
        if (t < cfg_.p_market + cfg_.p_ioc) {
            tif = TimeInForce::IOC;
            ++st.iocs;
        } else if (t < cfg_.p_market + cfg_.p_ioc + cfg_.p_fok) {
            tif = TimeInForce::FOK;
            ++st.foks;
        }

        // 2. 围绕实时中间价算价格：偏移 d = |N(0, σ)| 个 tick
        const Price d = static_cast<Price>(std::llround(std::fabs(rng_.normal()) * cfg_.price_stddev_ticks));
        const bool aggressive = rng_.uniform() < cfg_.p_aggressive;  // 15% 主动越过中间价吃单
        const Price mf = mid_floor(sym);  // 中间价偏低一格（买方基准）
        const Price mc = mf + 1;          // 中间价偏高一格（卖方基准）
        Price px;
        if (side == Side::Buy) {
            px = aggressive ? mc + d : mf - d;  // 买单：主动往上扫卖盘，被动往下挂买盘
        } else {
            px = aggressive ? mf - d : mc + d;  // 卖单：主动往下砸买盘，被动往上挂卖盘
        }
        return NewOrder{id, sym, side, OrderType::Limit, tif, clamp_price(px), qty};
    }

    // 构造一笔改单：一半走同价减量（快路径），一半走改价重排（慢路径）
    Request make_modify(SymbolId sym, OrderId id) {
        const auto* o = engine_.book(sym)->find(id);
        if (rng_.next() & 1) {
            return ModifyOrder{id, sym, o->price, rng_.range(1, o->qty)};  // 路径 A：同价减量
        }
        // 路径 B：改价，偏移 N(0, σ/2)；如果四舍五入刚好是 0 就强行 +1 确保真的改了价
        const Price shift =
            static_cast<Price>(std::llround(rng_.normal() * cfg_.price_stddev_ticks * 0.5));
        return ModifyOrder{id, sym, clamp_price(o->price + (shift == 0 ? 1 : shift)), random_qty()};
    }

    // 新单如果没全部成交而是挂进了盘口，记入 live_；撤单/改单不必立刻维护，pick_live 会懒清理
    void after_handle(SymbolId sym, const Request& req) {
        if (const auto* n = std::get_if<NewOrder>(&req)) {
            if (engine_.book(sym)->contains(n->id)) live_[sym].push_back(n->id);
        }
    }

    FlowConfig cfg_;
    Rng rng_;
    GenListener listener_;
    Engine engine_;  // 声明顺序很重要：engine_ 引用了 listener_，必须排在 listener_ 后面！
    SymbolConfig sym_cfg_;
    std::vector<std::vector<OrderId>> live_;  // 下标 = SymbolId：可能还挂着的订单 id
    OrderId next_id_ = 1;
};

}  // namespace

std::vector<FlowRecord> generate_flow(const FlowConfig& cfg, FlowHeader& header, FlowStats* stats) {
    FlowStats local;
    Generator g(cfg);
    return g.run(header, stats ? *stats : local);
}

}  // namespace lob