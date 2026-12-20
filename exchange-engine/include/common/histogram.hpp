#pragma once

#include <algorithm>  // 后面 percentile() 里会用到 std::min
#include <array>      // 固定大小数组 std::array（零堆分配，内存紧凑连续）
#include <cstdint>    // std::uint64_t / std::size_t
#include <limits>     // std::numeric_limits，用来拿 uint64_t 的最大值给 min_ 初始化

namespace lob {

class LatencyHistogram {
public:
    // constexpr 表示“编译时就算好结果”，运行时零开销，还能直接拿来当 std::array 的长度
    static constexpr unsigned kSubBits = 6;                  // 每档切 2^6 = 64 个子桶（最大相对误差 < 1/64 ≈ 1.56%）
    static constexpr std::uint64_t kSub = 1ull << kSubBits;  // 2^6 = 64
    static constexpr std::uint64_t kLinear = 2 * kSub;       // 128：0~127 每个整数独占 1 个桶，零误差
    // 64位整数最高指数是 63（2^63），从 e=7 到 e=63 一共 (63 - 7 + 1) = 57 = (63 - 6) 档
    // 总桶数 = 128 + 57 * 64 = 3776 个桶
    static constexpr std::size_t kBuckets = kLinear + (63 - kSubBits) * kSub;

    // 分桶规则
    static std::size_t bucket_of(std::uint64_t v) noexcept {
        // 1. 0~127
        if (v < kLinear) return static_cast<std::size_t>(v);

        // 2. [2^e, 2^(e+1)-1]
        // 2.1 找最高位的1，定位下界; eg v=1000, e = 63 - 54 = 9
        const unsigned e = 63u - static_cast<unsigned>(__builtin_clzll(v));

        // 2.2 区间内再分 2^6=64 个group，所以继续抠后面 6个 bits
        // v >> (e - kSubBits) 丢掉 6bits 后面的 bits，然后和 63& 就可以搞出挨着的6bits了
        const std::uint64_t sub = (v >> (e - kSubBits)) & (kSub - 1);

        // e - kSubBits - 1 = e - 6 - 1 = e - 7, e^7=128, 0~127 占了 e^7
        return static_cast<std::size_t>(kLinear + (e - kSubBits - 1) * kSub + sub);
    }

    static std::uint64_t upper_bound_of(std::size_t b) noexcept {
        if (b < kLinear) return b;

        // (b - kLinear) / kSub 第几个大区间？ kSubBits + 1 = 7 是 offset
        // [2^e, 2^(e+1)-1] e 从 7 开始编号； 第一个大区间 [2^7, 2^8-1] -> [128, 255]
        const std::uint64_t e = (b - kLinear) / kSub + kSubBits + 1;
        const std::uint64_t sub = (b - kLinear) % kSub;

        // 每个小桶多宽，每个大区间的宽度是 2^e, 再分64分，2^(e-6)
        const std::uint64_t width = 1ull << (e - kSubBits);

        const std::uint64_t lower = (1ull << e) + sub*width;

        return lower + (width - 1);
    }

    // record
    void record(std::uint64_t v) noexcept {
        ++buckets_[bucket_of(v)];
        ++count_;
        sum_ += v;
        if (v > max_) max_ = v;
        if (v < min_) min_ = v;
    }

    // p [0, 100], p=99.9 -> 99.9%
    std::uint64_t percentile(double p) const noexcept {
        if (count_ == 0) return 0;

        const double want = p / 100.0 * static_cast<double>(count_) - 1e-9;

        std::uint64_t rank = static_cast<std::uint64_t>(want < 0 ? 0 : want);
        if (static_cast<double>(rank) < want) ++rank;
        if (rank == 0) rank = 1;

        std::uint64_t seen = 0;
        for (std::size_t b=0; b < kBuckets; ++b) {
            seen += buckets_[b];
            if (seen >= rank) return std::min(upper_bound_of(b), max_);
        }
        return max_;
    }

    std::uint64_t count() const noexcept { return count_; }
    std::uint64_t max() const noexcept { return max_; }
    std::uint64_t min() const noexcept { return count_ ? min_ : 0; }
    double mean() const noexcept { return count_ ? static_cast<double>(sum_) / count_ : 0.0; }

    void reset() noexcept { *this = LatencyHistogram{}; }

private:
    // 【底部：这个类真正占用的内存——全都是固定大小，绝不向堆申请内存】

    // 核心：3776 个计分盒子，每个盒子存“落到这个区间的样本个数”
    // 末尾的 {} 极其关键：把 3776 个元素全部初始化为 0（不写 {} 里面全是随机垃圾值！）
    std::array<std::uint64_t, kBuckets> buckets_{};

    std::uint64_t count_ = 0;  // 一共记录了多少个样本（算分位数、均值要用）
    std::uint64_t sum_ = 0;    // 所有样本总和（算均值 mean 要用）
    std::uint64_t max_ = 0;    // 记录见过的真实最大值（无桶误差）

    // 最小值初始必须设为“正无穷大”（uint64_t 能表示的最大数）
    // 这样第一个样本进来时，一定满足 v < min_，能立刻把 min_ 刷新成真实样本值
    std::uint64_t min_ = std::numeric_limits<std::uint64_t>::max();
};

}  // namespace lob