#pragma once

#include <cstdint>

namespace lob {

template<class T>
class IntrusiveList {
public:
    bool empty() const noexcept { return head_ == nullptr; }
    std::uint32_t size() const noexcept { return size_; }
    T* front() const noexcept { return head_; }
    T* back() const noexcept { return tail_; }

    void push_back(T* n) noexcept {
        // a <-> b <-> tail; n
        n->prev = tail_;
        n->next = nullptr;

        if (tail_) {
            tail_->next = n;
        } else {
            head_ = n;
        }

        tail_ = n;
        ++size_;
    }

    void unlink(T* n) noexcept {
        assert(n != nullptr && size_ > 0);

        // 修改左连接，没有前驱，说明是删头结点
        // a <-> n <-> tail
        if (n->prev) {
            n->prev->next = n->next;
        } else {
            head_ = n->next;
        }

        // 修改右连接，没有后继，说明删的是尾节点
        if (n->next) {
            n->next->prev = n->prev;
        } else {
            tail_ = n->prev;
        }

        // 断链
        n->next = nullptr;
        n->prev = nullptr;
        --size_;
    }

    T* pop_front() noexcept {
        T* n = head_;
        unlink(n);
        return n;
    }

private:
    // 没有dummy head 和 dummy tail
    T* head_ = nullptr;
    T* tail_ = nullptr;
    std::uint32_t size_ = 0;
};
}