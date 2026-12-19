#pragma once // 防止同一个头文件被 #include 多次导致重复定义

#include <chrono>   // 提供 steady_clock（单调递增时钟）和纳秒单位转换
#include <cstdint>  // 提供固定宽度整数 std::uint64_t（64位无符号整数）
#include <thread>   

// 架构判断
#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>   // 引入编译器内置函数 __rdtsc() 的声明
#define LOB_HAS_RDTSC 1  // 打个开关标记：当前硬件支持 rdtsc
#endif

namespace lob {

// 给“时钟函数指针”起个别名：接收 0 个参数、返回 uint64_t 纳秒时间戳的函数
// 撮合引擎模板会用它来打成交时间戳（和 benchmark 本身解耦）
using ClockFn = std::uint64_t (*)();

// 单调时钟
inline std::uint64_t steady_clock_ns() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

// 读 CPU 的时间戳
inline std::uint64_t read_tsc() {
#ifdef LOB_HAS_RDTSC
    return __rdtsc();
#else
    return steady_clock_ns();
#endif
}

class TscCalibration {
public:
    explicit TscCalibration(int calibrate_ms = 50) {
#ifdef LOB_HAS_RDTSC
        const std::uint64_t t0 = steady_clock_ns();
        const std::uint64_t c0 = read_tsc();

        std::this_thread::sleep_for(std::chrono::milliseconds(calibrate_ms));

        const std::uint64_t t1 = steady_clock_ns();
        const std::uint64_t c1 = read_tsc();

        // 校准
        ns_per_tick_ = static_cast<double>(t1-t0) / static_cast<double>(c1-c0);
#else
        (void)calibrate_ms;
#endif
    }

    double ns_per_tick() const noexcept { return ns_per_tick_; }

    double ghz() const noexcept { return 1.0 / ns_per_tick_; }

    double to_ns(std::uint64_t ticks) const noexcept {
        return static_cast<double>(ticks) * ns_per_tick_;
    }

private:
    double ns_per_tick_ = 1.0;
};


} // namespace lob