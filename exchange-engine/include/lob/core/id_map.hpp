#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "lob/common/types.hpp"

namespace lob
{

    // 将活跃订单的 ID 映射到外部拥有的订单对象。
    // 调用方负责在回收订单对象之前删除对应的索引。
    template <class T>
    class OrderIdMap
    {
    public:
        explicit OrderIdMap(std::size_t expected = 1024)
        {
            // slots_.max_size() 根据 Slot 的大小和分配器的限制，得出的上限
            slots_.resize(capacity_for(expected, slots_.max_size()));
            update_layout();
        }

        T *find(OrderId key) const noexcept
        {
            // 从哈希给出的起点开始，沿连续槽位探测，末尾回绕到 0。
            for (std::size_t i = home(key);; i = (i + 1) & mask_)
            {
                const Slot &slot = slots_[i];

                // 插入会停在第一个空槽，删除也会维持探测链的连续性。
                // 因此从 home 出发遇到空槽，就可以判定查找未命中。
                if (slot.value == nullptr)
                {
                    return nullptr;
                }
                if (slot.key == key)
                {
                    return slot.value;
                }
            }
        }

        // 前置条件由调用方保证：value 非空，key 当前不存在。
        void insert(OrderId key, T *value)
        {
            assert(value != nullptr && find(key) == nullptr);

            // 当表已经占满一半，下一次插入前先扩容。
            // 表里始终留有空槽，因此未命中的探测一定能结束。
            if (size_ == capacity() / 2)
            {
                rehash();
            }

            place(key, value);
            ++size_;
        }

        bool erase(OrderId key) noexcept
        {
            // 第一段探测定位要删除的槽位。查找未命中时，表保持原状。
            std::size_t hole = home(key);
            for (;; hole = (hole + 1) & mask_)
            {
                if (slots_[hole].value == nullptr)
                {
                    return false;
                }
                if (slots_[hole].key == key)
                {
                    break;
                }
            }

            // 把被删位置视为逻辑空洞，从下一格开始检查连续占用的槽位。
            for (std::size_t i = (hole + 1) & mask_;
                 slots_[i].value != nullptr;
                 i = (i + 1) & mask_)
            {

                const std::size_t origin = home(slots_[i].key);

                // 用无符号减法和掩码计算从起点向前走的环形距离。
                const std::size_t distance_to_hole = (hole - origin) & mask_;
                const std::size_t distance_to_slot = (i - origin) & mask_;

                // 如果从 origin 出发会先经过空洞、再到达 i，
                // 清空当前空洞会让 find 提前结束，所以要把该元素移进空洞。
                // 搬完后，元素原来的槽位成为新的逻辑空洞。
                if (distance_to_hole < distance_to_slot)
                {
                    slots_[hole] = slots_[i];
                    hole = i;
                }
            }

            // 扫到原本就为空的槽位后，才清掉最后一个逻辑空洞。
            slots_[hole] = Slot{};
            --size_;
            return true;
        }

        std::size_t size() const noexcept { return size_; }
        std::size_t capacity() const noexcept { return slots_.size(); }
        std::size_t rehash_count() const noexcept { return rehash_count_; }

    private:
        struct Slot
        {
            OrderId key = 0;
            T *value = nullptr; // nullptr 表示空槽，所以 key 为 0 也能正常存储。
        };

        static std::size_t capacity_for(std::size_t expected,
                                        std::size_t max_capacity)
        {
            std::size_t cap = 16;

            // 插入 expected 个元素后，负载因子最多为 50%。
            // 用除法比较，避免先计算 expected * 2 发生无符号回绕。
            while (expected > cap / 2)
            {
                if (cap > max_capacity / 2)
                {
                    throw std::length_error("OrderIdMap capacity exceeds max_size");
                }
                cap *= 2;
            }
            return cap;
        }

        void update_layout() noexcept
        {
            // 容量是 2 的幂，所以 index & mask_ 等价于 index % capacity()。
            mask_ = capacity() - 1;

            // 如果容量为 2^m，就取 64 位哈希值的最高 m 位作为起点。
            // 每把容量除以 2 一次，就少右移一位。
            shift_ = 64;
            for (std::size_t cap = capacity(); cap > 1; cap >>= 1)
            {
                --shift_;
            }
        }

        std::size_t home(OrderId key) const noexcept
        {
            constexpr std::uint64_t multiplier = 0x9E3779B97F4A7C15ull;

            // 乘积按模 2^64 计算。先保留 64 位结果，再右移取高位。
            const std::uint64_t hash = key * multiplier;
            return static_cast<std::size_t>(hash >> shift_);
        }

        void place(OrderId key, T *value) noexcept
        {
            // 普通插入和扩容重建共用同一套线性探测规则。
            std::size_t i = home(key);
            while (slots_[i].value != nullptr)
            {
                i = (i + 1) & mask_;
            }
            slots_[i] = Slot{key, value};
        }

        void rehash()
        {
            const std::size_t new_capacity = capacity_for(size_ + 1, slots_.max_size());

            // 先分配新数组。若分配抛异常，旧槽位和元数据仍然有效。
            std::vector<Slot> replacement(new_capacity); // 可能会有异常
            slots_.swap(replacement);                    // 交换后，replacement 持有旧槽位。
            update_layout();

            for (const Slot &old_slot : replacement)
            {
                if (old_slot.value != nullptr)
                {
                    // 容量变了，必须按新的 home 重新定位。订单指针值保持原样。
                    place(old_slot.key, old_slot.value);
                }
            }
            ++rehash_count_;
        }

        std::vector<Slot> slots_;
        std::size_t mask_ = 0;
        unsigned shift_ = 64;
        std::size_t size_ = 0;
        std::size_t rehash_count_ = 0;
    };

} // namespace lob