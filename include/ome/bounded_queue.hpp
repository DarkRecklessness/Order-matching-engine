#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

namespace ome {

template <typename T>
class BoundedQueue {
public:
    explicit BoundedQueue(std::size_t capacity) : capacity_(capacity) {}

    bool TryPush(T value) {
        std::scoped_lock lock(mutex_);
        if (closed_ || queue_.size() == capacity_) {
            return false;
        }
        queue_.push_back(std::move(value));
        readable_.notify_one();
        return true;
    }

    bool Push(T value) {
        std::unique_lock lock(mutex_);
        writable_.wait(lock, [this] { return closed_ || queue_.size() < capacity_; });
        if (closed_) {
            return false;
        }
        queue_.push_back(std::move(value));
        readable_.notify_one();
        return true;
    }

    std::optional<T> TryPop() {
        std::scoped_lock lock(mutex_);
        return PopFront();
    }

    std::optional<T> Pop() {
        std::unique_lock lock(mutex_);
        readable_.wait(lock, [this] { return closed_ || !queue_.empty(); });
        return PopFront();
    }

    bool Empty() const {
        std::scoped_lock lock(mutex_);
        return queue_.empty();
    }

    void Close() {
        std::scoped_lock lock(mutex_);
        closed_ = true;
        readable_.notify_all();
        writable_.notify_all();
    }

private:
    std::optional<T> PopFront() {
        if (queue_.empty()) {
            return std::nullopt;
        }
        T value = std::move(queue_.front());
        queue_.pop_front();
        writable_.notify_one();
        return value;
    }

    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable readable_;
    std::condition_variable writable_;
    std::deque<T> queue_;
    bool closed_ = false;
};

}  // namespace ome
