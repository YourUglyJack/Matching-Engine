#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace lob {

// 每个下标对应一个价位。
// 第 i 位为 1，表示第 i 个价位有挂单；为 0，表示该价位为空。
class LevelBitmap {
public:
    LevelBitmap() = default;

    // bits 是价位总数。每个 uint64_t 容纳 64 个价位。
    // 所有字初始化为 0，表示订单簿的每个价位一开始都是空的。
    explicit LevelBitmap(std::size_t bits)
        : words_(word_count_for(bits), 0), bits_(bits) {}

    void set(std::size_t i) noexcept {
        assert(i < bits_);

        // i / 64 决定目标在哪个字里。
        // OR 把目标位设为 1，同时保留字内其余位。
        words_[i / kBitsPerWord] |= bit_mask(i);
    }

    void clear(std::size_t i) noexcept {
        assert(i < bits_);

        // 掩码取反后，只有目标位为 0。AND 会清掉这一位。
        words_[i / kBitsPerWord] &= ~bit_mask(i);
    }

    bool test(std::size_t i) const noexcept {
        assert(i < bits_);

        // AND 提取目标位，结果非零就说明该价位有挂单。
        return (words_[i / kBitsPerWord] & bit_mask(i)) != 0;
    }

    // 从 from 开始向下标更大的方向找，包含 from。
    // 负数起点按 0 处理，找不到返回 -1。
    std::int64_t find_next(std::int64_t from) const noexcept {
        // 实际上 from 不会有负数传进来，防御性 code
        const auto start = from < 0 ? std::uint64_t{0} : static_cast<std::uint64_t>(from);
        if (start >= bits_) {
            return -1;
        }

        std::size_t w = static_cast<std::size_t>(start / kBitsPerWord);
        const auto b = start % kBitsPerWord;

        // 只给起点所在的字加掩码。全 1 左移 b 位后，
        // 第 0 到第 b - 1 位被清掉，第 b 位及以上仍可以参与查找。
        std::uint64_t word = words_[w] & (kAllBits << b);

        // 一个字等于 0，表示这一组里没有可选的价位。
        // 后续字里的所有下标都大于 from，可以直接扫描整个字。
        while (word == 0) {
            ++w;
            if (w == words_.size()) {
                return -1;
            }
            word = words_[w];
        }

        // 先找到字内最低的 1，再加上这个字对应的起始下标。
        return static_cast<std::int64_t>(w * kBitsPerWord + lowest_set_bit(word));
    }

    // 从 from 开始向下标更小的方向找，包含 from。
    // 起点大于最后一个下标时，从最后一个合法下标开始。
    // 找不到返回 -1。
    std::int64_t find_prev(std::int64_t from) const noexcept {
        // 空位图没有合法下标，先返回，避免后面计算 bits_ - 1。
        if (from < 0 || bits_ == 0) {
            return -1;
        }

        auto start = static_cast<std::uint64_t>(from);
        if (start >= bits_) {
            start = bits_ - 1;
        }

        std::size_t w = static_cast<std::size_t>(start / kBitsPerWord);
        const auto b = start % kBitsPerWord;

        // 只保留第 0 到第 b 位，包含第 b 位。
        // 例如 b == 2 时，(1 << 3) - 1 得到二进制 111。
        // b == 63 时需要保留整字，直接用全 1，避免左移 64 位。
        const std::uint64_t keep = b == kBitsPerWord - 1
            ? kAllBits
            : (std::uint64_t{1} << (b + 1)) - 1;
        std::uint64_t word = words_[w] & keep;

        // 向前跨字。先检查 w == 0，再递减无符号下标。
        while (word == 0) {
            if (w == 0) {
                return -1;
            }
            --w;
            word = words_[w];
        }

        // 字内最高的 1，就是这一组中离起点最近的候选价位。
        return static_cast<std::int64_t>(w * kBitsPerWord + highest_set_bit(word));
    }

    // 返回价位总数。words_.size() 则是底层 64 位字的个数。
    std::size_t size() const noexcept { return bits_; }

private:
    static constexpr std::size_t kBitsPerWord = 64;
    static constexpr std::uint64_t kAllBits = ~std::uint64_t{0};

    static std::size_t word_count_for(std::size_t bits) {
        // 查找用 int64_t 返回下标，所以最大合法下标也必须能表示。
        constexpr auto max_index =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        if (bits != 0 && bits - 1 > max_index) {
            throw std::length_error("LevelBitmap index exceeds int64_t");
        }

        // 向上取整。65 个价位需要两个字，最后一个字只用 1 位。
        // 先除再看余数，也避免了先算 bits + 63 的溢出问题。
        return bits / kBitsPerWord + (bits % kBitsPerWord != 0);
    }

    static std::uint64_t bit_mask(std::size_t i) noexcept {
        // i % 64 给出字内偏移，范围为 0 到 63。
        return std::uint64_t{1} << (i % kBitsPerWord);
    }

    // 调用方已经跳过了值为 0 的字，因此这里一定至少有一个 1。
    static unsigned lowest_set_bit(std::uint64_t word) noexcept {
#if defined(__GNUC__) || defined(__clang__)
        // CTZ 从低位开始数连续的 0。计数就是最低的 1 的下标。
        return static_cast<unsigned>(__builtin_ctzll(word));
#else
        unsigned bit = 0;
        while ((word & 1) == 0) {
            word >>= 1;
            ++bit;
        }
        return bit;
#endif
    }

    static unsigned highest_set_bit(std::uint64_t word) noexcept {
#if defined(__GNUC__) || defined(__clang__)
        // CLZ 从高位开始数连续的 0。用 63 减去计数，得到位下标。
        return 63u - static_cast<unsigned>(__builtin_clzll(word));
#else
        unsigned bit = 0;
        while ((word >>= 1) != 0) {
            ++bit;
        }
        return bit;
#endif
    }

    std::vector<std::uint64_t> words_;
    std::size_t bits_ = 0;
};

}  // namespace lob