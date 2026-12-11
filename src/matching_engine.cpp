#include "ome/matching_engine.hpp"

#include <algorithm>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace ome {

TradingRules TradingRules::Load(const std::filesystem::path& path) {
    std::ifstream input(path);
    TradingRules rules;
    std::string line;
    bool loaded = false;
    while (std::getline(input, line)) {
        std::istringstream row(line);
        row >> std::ws;
        if (row.eof() || row.peek() == '#') {
            continue;
        }
        if (line.find('-') != std::string::npos) {
            throw std::runtime_error("negative trading limit");
        }
        if (loaded || !(row >> rules.min_price >> rules.max_price >> rules.max_quantity >> rules.max_open)) {
            throw std::runtime_error("expected one row of shared trading rules");
        }
        loaded = true;
        std::string extra;
        if (row >> extra) {
            throw std::runtime_error("extra trading rules field");
        }
    }
    if (!input.eof() || !loaded) {
        throw std::runtime_error("cannot read trading rules");
    }
    return rules;
}

std::string TradingRules::ReplayKey() const {
    std::ostringstream key;
    key << "matching-v1 " << min_price << ' ' << max_price << ' ' << max_quantity << ' ' << max_open;
    return key.str();
}

MatchingEngine::MatchingEngine(TradingRules rules) : rules_(std::move(rules)) {
    if (!rules_.min_price || rules_.min_price > rules_.max_price) {
        throw std::invalid_argument("invalid price corridor");
    }
}

std::vector<Report> MatchingEngine::Apply(const SequencedCommand& entry) {
    const auto& [actor, payload] = entry.command;
    if (!IsAuthorized(actor.role, payload)) {
        return {{actor.id, Status::Forbidden, ClientOrderId(payload)}};
    }
    if (const auto* order = std::get_if<NewOrder>(&payload)) {
        return Place(actor.id, *order);
    }
    if (const auto* cancel = std::get_if<CancelOrder>(&payload)) {
        return Cancel(actor.id, cancel->client_order_id);
    }
    if (std::holds_alternative<ListOwnOrders>(payload)) {
        std::vector<Report> reports;
        reports.push_back({actor.id, Status::Accepted, 0, GetOwnOrders(actor.id)});
        return reports;
    }
    if (std::holds_alternative<GetBookSnapshot>(payload)) {
        std::vector<Report> reports;
        reports.push_back({actor.id, Status::Accepted, 0, Snapshot()});
        return reports;
    }
    if (const auto* kill = std::get_if<KillSwitch>(&payload)) {
        return BlockTrader(actor.id, kill->participant_id);
    }
    if (const auto* unblock = std::get_if<Unblock>(&payload)) {
        const auto trader = traders_.find(unblock->participant_id);
        if (trader != traders_.end()) trader->second.blocked = false;
        return {{actor.id, Status::Accepted, 0}};
    }
    if (const auto* limits = std::get_if<SetLimits>(&payload)) {
        if (!limits->corridor.Valid()) return {{actor.id, Status::InvalidMessage, 0}};
        rules_ = {limits->corridor.min_price, limits->corridor.max_price, limits->max_quantity, limits->max_open};
        return {{actor.id, Status::Accepted, 0}};
    }
    if (const auto* open = std::get_if<OpenTrading>(&payload)) {
        if (open->corridor) {
            if (!open->corridor->Valid()) return {{actor.id, Status::InvalidMessage, 0}};
            rules_.min_price = open->corridor->min_price;
            rules_.max_price = open->corridor->max_price;
        }
        open_ = true;
        return {{actor.id, Status::Accepted, 0}};
    }
    open_ = false;
    std::vector<Report> reports{{actor.id, Status::Accepted, 0}};
    Clear(bids_, reports);
    Clear(asks_, reports);
    return reports;
}

std::vector<Report> MatchingEngine::Place(std::uint64_t owner, const NewOrder& request) {
    const auto id = request.client_order_id;
    if (!open_) {
        return {{owner, Status::TradingClosed, id}};
    }
    auto& trader = traders_.try_emplace(owner, &pool_).first->second;
    if (trader.blocked) return {{owner, Status::ParticipantBlocked, id}};
    if (id <= trader.last_id) {
        return {{owner, Status::DuplicateOrder, id}};
    }
    if (request.price_ticks < rules_.min_price || request.price_ticks > rules_.max_price) {
        return {{owner, Status::PriceOutsideCorridor, id}};
    }
    if (!request.quantity || request.quantity > rules_.max_quantity ||
        request.quantity > std::numeric_limits<std::uint64_t>::max() / request.price_ticks) {
        return {{owner, Status::QuantityLimit, id}};
    }
    if (trader.active.size() >= rules_.max_open) {
        return {{owner, Status::OrderLimit, id}};
    }

    const bool buy = request.side == Side::Buy;
    auto& book = buy ? bids_ : asks_;
    auto level_hint = book.end();
    if (request.mode == OrderMode::Limit) {
        level_hint = book.lower_bound(request.price_ticks);
        // If this price already rests on our side, an uncrossed book cannot fill us.
        if (level_hint != book.end() && level_hint->first == request.price_ticks &&
            request.quantity > std::numeric_limits<std::uint64_t>::max() - level_hint->second.quantity) {
            return {{owner, Status::QuantityLimit, id}};
        }
    }

    // Only admitted orders consume client and exchange IDs. A command has at most one new order.
    trader.last_id = id;
    Order incoming{owner,
                   id,
                   {++last_exchange_id_, request.instrument_id, request.side, request.price_ticks,
                    request.quantity, request.quantity}};
    auto& remaining = incoming.state.remaining_quantity;
    auto& opposite = buy ? asks_ : bids_;
    std::vector<Report> reports;
    while (remaining && !opposite.empty()) {
        const auto level = buy ? opposite.begin() : std::prev(opposite.end());
        const auto price = level->first;
        if (buy ? price > request.price_ticks : price < request.price_ticks) {
            break;
        }
        auto& queue = level->second.orders;
        auto& maker = queue.front();
        const auto quantity = std::min(remaining, maker.state.remaining_quantity);
        ++last_book_event_;  // One public execution per passive order filled.
        level->second.quantity -= quantity;
        remaining -= quantity;
        maker.state.remaining_quantity -= quantity;
        reports.push_back({maker.owner, Status::Accepted, maker.client_id,
                           OrderExecution{maker.state, price, quantity, LiquidityRole::Maker}});
        reports.push_back({owner, Status::Accepted, id,
                           OrderExecution{incoming.state, price, quantity, LiquidityRole::Taker}});
        if (!maker.state.remaining_quantity) {
            traders_.at(maker.owner).active.erase(maker.client_id);
            queue.pop_front();
            if (queue.empty()) {
                opposite.erase(level);
            }
        }
    }
    if (remaining && request.mode == OrderMode::Ioc) {
        reports.push_back(Cancellation(incoming, CancelReason::IocRemainder));
    } else if (remaining) {
        const auto level = book.try_emplace(level_hint, request.price_ticks, &pool_);
        auto& queue = level->second.orders;
        const auto resting = queue.insert(queue.end(), incoming);
        ++last_book_event_;
        level->second.quantity += remaining;
        trader.active.emplace(id, Location{level, resting});
        reports.push_back({owner, Status::Accepted, id, OrderAccepted{incoming.state}});
    }
    return reports;
}

BookSnapshot MatchingEngine::Snapshot() const {
    BookSnapshot snapshot{last_book_event_, {}};
    const auto append_level = [&](const Level& level) {
        for (const auto& order : level.orders) {
            const auto& state = order.state;
            snapshot.orders.push_back({state.exchange_order_id, state.side, state.limit_price_ticks,
                                       state.remaining_quantity});
        }
    };
    for (auto it = bids_.rbegin(); it != bids_.rend(); ++it) {
        append_level(it->second);
    }
    for (const auto& [price, level] : asks_) {
        append_level(level);
    }
    return snapshot;
}

OwnOrders MatchingEngine::GetOwnOrders(std::uint64_t owner) const {
    OwnOrders result;
    const auto trader = traders_.find(owner);
    if (trader != traders_.end()) {
        result.entries.reserve(trader->second.active.size());
        for (const auto& [id, location] : trader->second.active) {
            result.entries.push_back({id, location.order->state});
        }
        std::ranges::sort(result.entries, {}, &ActiveOrder::client_order_id);
    }
    return result;
}

Report MatchingEngine::Cancellation(Order& order, CancelReason reason) {
    const auto quantity = order.state.remaining_quantity;
    order.state.remaining_quantity = 0;
    return {order.owner, Status::Accepted, order.client_id, OrderCancelled{order.state, quantity, reason}};
}

std::vector<Report> MatchingEngine::Cancel(std::uint64_t owner, std::uint64_t id) {
    const auto trader = traders_.find(owner);
    if (trader == traders_.end()) {
        return {{owner, Status::OrderNotFound, id}};
    }
    auto& active = trader->second.active;
    const auto found = active.find(id);
    if (found == active.end()) {
        return {{owner, Status::OrderNotFound, id}};
    }
    auto report = RemoveOrder(found->second, CancelReason::UserRequest);
    active.erase(found);
    return {report};
}

Report MatchingEngine::RemoveOrder(Location location, CancelReason reason) {
    const auto [level, order] = location;
    auto& book = order->state.side == Side::Buy ? bids_ : asks_;
    ++last_book_event_;
    level->second.quantity -= order->state.remaining_quantity;
    auto report = Cancellation(*order, reason);
    level->second.orders.erase(order);
    if (level->second.orders.empty()) {
        book.erase(level);
    }
    return report;
}

std::vector<Report> MatchingEngine::BlockTrader(std::uint64_t admin, std::uint64_t participant) {
    auto& trader = traders_.try_emplace(participant, &pool_).first->second;
    trader.blocked = true;
    std::vector<Report> reports;
    reports.reserve(1 + trader.active.size());
    reports.push_back({admin, Status::Accepted, 0});
    for (const auto& [id, location] : trader.active) {
        reports.push_back(RemoveOrder(location, CancelReason::KillSwitch));
    }
    trader.active.clear();
    // Hash iteration order is not part of the private report protocol.
    std::sort(reports.begin() + 1, reports.end(), [](const Report& a, const Report& b) {
        return a.client_order_id < b.client_order_id;
    });
    return reports;
}

void MatchingEngine::Clear(Book& book, std::vector<Report>& reports) {
    // Price then FIFO, never hash-table iteration: replay must reproduce report indices.
    for (auto& [price, level] : book) {
        for (auto& order : level.orders) {
            ++last_book_event_;
            traders_.at(order.owner).active.erase(order.client_id);
            reports.push_back(Cancellation(order, CancelReason::TradingClosed));
        }
    }
    book.clear();
}

}  // namespace ome
