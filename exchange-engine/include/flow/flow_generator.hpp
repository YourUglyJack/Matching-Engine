#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "flow/flow_format.hpp"

namespace lob {

struct FlowConfig {
    std::uint64_t seed = 42;             // 固定随机种子，保证完全可复现
    std::size_t num_requests = 1'000'000;// 默认造 100 万条请求（C++14 起支持单引号当千分位分隔符）
    std::uint32_t num_symbols = 1;       // 品种数量

    // 三类请求的基础权重
    double p_new = 0.50;
    double p_cancel = 0.40;
    double p_modify = 0.10;

    // 新单中各类型的占比（剩下的 1 - 0.03 - 0.05 - 0.02 = 90% 是普通限价 GTC）
    double p_market = 0.03;  // 市价 IOC
    double p_ioc = 0.05;     // 限价 IOC
    double p_fok = 0.02;     // 限价 FOK

    double p_aggressive = 0.15;          // 15% 主动跨过中间价立即吃单成交，85% 被动挂单
    double price_stddev_ticks = 5.0;     // 价格分布标准差：tight=5（集中），wide=300（稀疏）
    std::size_t target_resting = 5000;   // 每个品种的目标稳态挂单数（负反馈锚点）

    Price mid = 100'000;                 // 初始中间价（tick）
    Price band_ticks = 50'000;           // 价格带范围 = [mid - band, mid + band]
    Qty qty_min = 1;
    Qty qty_max = 100;
};

// 根据名字套用预设档位："tight"（σ=5）或 "wide"（σ=300）；不认识的名字返回 false
bool apply_profile(FlowConfig& cfg, const std::string& profile);

// 生成完毕后的统计汇总（顺便记录 peak_resting 写进 FlowHeader）
struct FlowStats {
    std::size_t news = 0, cancels = 0, modifies = 0;
    std::size_t markets = 0, iocs = 0, foks = 0;
    std::size_t trades = 0;
    std::size_t peak_resting = 0;        // 全程同时挂着的最大订单数
    std::size_t final_resting = 0;       // 结束时剩余挂单数
    double avg_levels_per_side = 0;      // 抽样平均：每边非空价位数（验证 tight ~19 档 / wide ~587 档）
};

// 核心入口：按配方生成订单流，填好 header（和可选的 stats）
std::vector<FlowRecord> generate_flow(const FlowConfig& cfg, FlowHeader& header, FlowStats* stats = nullptr);

}  // namespace lob