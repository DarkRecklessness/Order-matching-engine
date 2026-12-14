#pragma once

#include <chrono>
#include <cstddef>

namespace ome {

class MessageRate {
public:
    using Clock = std::chrono::steady_clock;
    enum class Decision { Accept, Reject, Close };

    explicit MessageRate(Clock::time_point started) : window_start_(started) {}

    Decision Receive(Clock::time_point now) {
        if (now - window_start_ >= std::chrono::seconds(1)) {
            window_start_ = now;
            messages_ = 0;
        }
        ++messages_;
        if (messages_ <= messages_per_window) {
            return Decision::Accept;
        }
        if (messages_ <= messages_per_window + rate_limit_replies) {
            return Decision::Reject;
        }
        return Decision::Close;
    }

private:
    static constexpr std::size_t messages_per_window = 1024;
    static constexpr std::size_t rate_limit_replies = 4;

    Clock::time_point window_start_;
    std::size_t messages_ = 0;
};

}  // namespace ome
