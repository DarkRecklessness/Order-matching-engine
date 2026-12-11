#include "ome/mock_engine.hpp"

namespace ome {

std::vector<Report> MockEngine::Apply(const SequencedCommand& entry) {
    const auto& [actor, payload] = entry.command;
    Report report{actor.id, Status::MockAccepted, ClientOrderId(payload)};
    if (const auto* order = std::get_if<NewOrder>(&payload)) {
        report.status = PlaceOrder(actor.id, *order);
    } else if (const auto* cancel = std::get_if<CancelOrder>(&payload)) {
        report.status = CancelExistingOrder(actor.id, *cancel);
    } else if (std::holds_alternative<ListOwnOrders>(payload)) {
        report.status = Status::InvalidMessage;  // Mock has no price or remaining quantity.
    } else {
        trading_open_ = std::holds_alternative<OpenTrading>(payload);
        if (!trading_open_) {
            for (auto& [id, trader] : traders_) {
                trader.active_orders.clear();
            }
        }
    }
    return {report};
}

Status MockEngine::PlaceOrder(std::uint64_t participant, const NewOrder& order) {
    if (!trading_open_) {
        return Status::TradingClosed;
    }
    auto& trader = traders_[participant];
    if (order.client_order_id <= trader.last_order_id) {
        return Status::DuplicateOrder;
    }
    if (trader.active_orders.size() >= 256) {
        return Status::OrderLimit;
    }
    trader.last_order_id = order.client_order_id;
    if (order.mode == OrderMode::Limit) {
        trader.active_orders.insert(order.client_order_id);
    }
    return Status::MockAccepted;
}

Status MockEngine::CancelExistingOrder(std::uint64_t participant, const CancelOrder& cancel) {
    const auto trader = traders_.find(participant);
    if (trader == traders_.end() || trader->second.active_orders.erase(cancel.client_order_id) == 0) {
        return Status::OrderNotFound;
    }
    return Status::MockAccepted;
}

}  // namespace ome
