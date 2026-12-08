#pragma once

#include "ome/command.hpp"

#include <unordered_map>
#include <unordered_set>

namespace ome {

// Session and ownership checks only: no order book and no simulated fills.
class MockEngine final : public Engine {
public:
    std::vector<Report> Apply(const SequencedCommand& command) override;

private:
    struct TraderState {
        std::uint64_t last_order_id = 0;
        std::unordered_set<std::uint64_t> active_orders;
    };

    Status PlaceOrder(std::uint64_t participant, const NewOrder& order);
    Status CancelExistingOrder(std::uint64_t participant, const CancelOrder& cancel);

    bool trading_open_ = false;
    std::unordered_map<std::uint64_t, TraderState> traders_;
};

}  // namespace ome
