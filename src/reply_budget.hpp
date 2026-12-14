#pragma once

#include <cstddef>
#include <mutex>

namespace ome {

class ReplyBudget {
public:
    explicit ReplyBudget(std::size_t max_bytes) : max_bytes_(max_bytes) {}

    bool TryReserve(std::size_t bytes) {
        std::scoped_lock lock(mutex_);
        if (entries_ == max_entries || bytes > max_bytes_ - bytes_) return false;
        ++entries_;
        bytes_ += bytes;
        return true;
    }

    void Release(std::size_t bytes) {
        std::scoped_lock lock(mutex_);
        --entries_;
        bytes_ -= bytes;
    }

private:
    static constexpr std::size_t max_entries = 64;
    const std::size_t max_bytes_;
    std::mutex mutex_;
    std::size_t entries_ = 0;
    std::size_t bytes_ = 0;
};

}  // namespace ome
