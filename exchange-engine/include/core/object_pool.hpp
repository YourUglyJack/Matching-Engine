#pragma once

#include <cassert>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

// 检测 GCC / Clang 是否启用了 AddressSanitizer。
#if defined(__SANITIZE_ADDRESS__)
#define LOB_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define LOB_ASAN 1
#endif
#endif

#ifdef LOB_ASAN
#include <sanitizer/asan_interface.h>
#define LOB_POISON(p, n) ASAN_POISON_MEMORY_REGION((p), (n))
#define LOB_UNPOISON(p, n) ASAN_UNPOISON_MEMORY_REGION((p), (n))
#else
#define LOB_POISON(p, n) ((void)(p), (void)(n))
#define LOB_UNPOISON(p, n) ((void)(p), (void)(n))
#endif

namespace lob {
template<class T>
class ObjectPool {
public:
    explicit ObjectPool(std::size_t initial_capacity = 1024) {
        grow(initial_capacity < 16 ? 16 : initial_capacity);
        grow_count_ = 0;
    }

    ObjectPool(const ObjectPool&) = delete; // 禁止拷贝构造
    ObjectPool& operator=(const ObjectPool&) = delete; // 禁止拷贝赋值
    ObjectPool(ObjectPool&&) noexcept = default; // 默认移动构造
    ObjectPool& operator=(ObjectPool&&) noexcept = default; // 默认移动赋值
    
    T* acquire() {
        if (free_.empty()) {
            grow(capacity_);
        }

        T* p = free_.back();
        free_.pop_back();
        LOB_UNPOISON(p, sizeof(T));
        ++live_;
        return p;
    }

    void release(T* p) noexcept {
        assert(p!=nullptr && live_ > 0);
        
        LOB_POISON(p, sizeof(T));
        free_.push_back(p);
        --live_;
    }

    std::size_t live() const noexcept { return live_; }
    std::size_t capacity() const noexcept { return capacity_; }
    std::size_t grow_count() const noexcept { return grow_count_; }

private:
    // 新增一个包含n个对象的内存块
    void grow(std::size_t n) {
        std::unique_ptr<T[]> chunk(new T[n]);

        free_.reserve(capacity_ + n);

        T* base = chunk.get();
        chunks_.push_back(std::move(chunk));
        capacity_ += n;

        // free_: [ &base[3], &base[2], &base[1], &base[0] ]
        for (std::size_t i = n; i-- > 0;) {
            free_.push_back(base + i);
            LOB_POISON(base + i, sizeof(T));
        }
        ++grow_count_;
    }
    std::vector<std::unique_ptr<T[]>> chunks_; // 全部对象的内存
    std::vector<T*> free_; // 空闲格子的 stack，注意 是 stack

    std::size_t capacity_ = 0;
    std::size_t live_ = 0; // 已经借出的数量
    std::size_t grow_count_ = 0;
};
}