#include <gtest/gtest.h>

#include <limits>

#include "ome/matching_engine.hpp"
#include "ome/protocol.hpp"

namespace ome {
namespace {

class Session {
public:
    explicit Session(TradingRules rules = {}) : engine(std::move(rules)) { Admin(OpenTrading{}); }

    std::vector<Report> Trade(std::uint64_t owner, CommandPayload command) {
        return engine.Apply({++sequence, 0, {{owner, Role::Trader}, command}});
    }
    std::vector<Report> Admin(CommandPayload command) {
        return engine.Apply({++sequence, 0, {{1, Role::Admin}, command}});
    }
    MatchingEngine engine;
    std::uint64_t sequence = 0;
};

NewOrder Limit(std::uint64_t id, Side side, std::uint64_t price, std::uint64_t quantity) {
    return {id, 1, side, OrderMode::Limit, price, quantity};
}

TEST(MatchingEngine, BlockSurvivesReopeningAndDoesNotConsumeRejectedOrderId) {
    Session session;
    EXPECT_EQ(session.Admin(KillSwitch{2}).size(), 1u);  // Trader has never placed an order.
    session.Admin(CloseTrading{});
    session.Admin(OpenTrading{});
    EXPECT_EQ(session.Trade(2, Limit(7, Side::Sell, 100, 8))[0].status, Status::ParticipantBlocked);
    session.Admin(Unblock{2});
    session.Trade(2, Limit(7, Side::Sell, 100, 8));
    session.Trade(3, Limit(1, Side::Buy, 100, 3));
    session.Trade(2, Limit(8, Side::Buy, 90, 2));
    const auto reports = session.Admin(KillSwitch{2});
    ASSERT_EQ(reports.size(), 3u);
    EXPECT_EQ(reports[1].client_order_id, 7u);
    const auto& cancel = std::get<OrderCancelled>(reports[1].event);
    EXPECT_EQ(cancel.reason, CancelReason::KillSwitch);
    EXPECT_EQ(cancel.cancelled_quantity, 5u);
    EXPECT_EQ(cancel.order.remaining_quantity, 0u);
    EXPECT_EQ(reports[2].client_order_id, 8u);
    EXPECT_EQ(session.Admin(KillSwitch{2}).size(), 1u);
    session.Admin(Unblock{2});
    EXPECT_EQ(session.Trade(2, Limit(7, Side::Sell, 100, 8))[0].status, Status::DuplicateOrder);
    EXPECT_EQ(session.Trade(2, CancelOrder{8})[0].status, Status::OrderNotFound);
}

TEST(MatchingEngine, AdminLimitsAffectSubsequentAdmissionsOnly) {
    Session session;
    session.Admin(CloseTrading{});
    EXPECT_EQ(session.Admin(SetLimits{{90, 110}, 8, 2})[0].status, Status::Accepted);
    EXPECT_EQ(session.Trade(2, Limit(10, Side::Buy, 95, 8))[0].status, Status::TradingClosed);
    EXPECT_EQ(session.Admin(OpenTrading{PriceCorridor{95, 105}})[0].status, Status::Accepted);
    EXPECT_EQ(session.Trade(2, Limit(10, Side::Buy, 94, 8))[0].status, Status::PriceOutsideCorridor);
    EXPECT_EQ(session.Trade(2, Limit(10, Side::Buy, 95, 8))[0].status, Status::Accepted);
    EXPECT_EQ(session.Trade(3, SetLimits{{1, 200}, 100, 100})[0].status, Status::Forbidden);
    EXPECT_EQ(session.Admin(SetLimits{{100, 101}, 3, 1})[0].status, Status::Accepted);
    EXPECT_EQ(session.Admin(SetLimits{{101, 100}, 0, 0})[0].status, Status::InvalidMessage);
    EXPECT_EQ(session.Trade(2, Limit(11, Side::Buy, 95, 1))[0].status, Status::PriceOutsideCorridor);
    EXPECT_EQ(session.Trade(2, Limit(11, Side::Buy, 100, 4))[0].status, Status::QuantityLimit);
    EXPECT_EQ(session.Trade(2, Limit(11, Side::Buy, 100, 3))[0].status, Status::OrderLimit);
    const auto cancel = session.Trade(2, CancelOrder{10});
    EXPECT_EQ(std::get<OrderCancelled>(cancel[0].event).cancelled_quantity, 8u);
    EXPECT_EQ(session.Trade(2, Limit(11, Side::Buy, 101, 3))[0].status, Status::Accepted);
}

TEST(MatchingEngine, PublicSnapshotPreservesPriceTimeAndIsIndependentOfOwners) {
    const auto populate = [](Session& session, std::uint64_t a, std::uint64_t b) {
        session.Trade(a, Limit(10, Side::Buy, 95, 4));
        session.Trade(b, Limit(12, Side::Buy, 96, 5));
        session.Trade(a, Limit(11, Side::Buy, 96, 6));
        session.Trade(b, Limit(13, Side::Sell, 105, 7));
        session.Trade(a, Limit(12, Side::Sell, 100, 8));
        session.Trade(b, Limit(14, Side::Sell, 96, 2));
    };
    Session first, swapped;
    populate(first, 2, 3);
    populate(swapped, 3, 2);
    const auto reports = first.Trade(2, GetBookSnapshot{});
    const auto other = swapped.Trade(3, GetBookSnapshot{});
    const auto& snapshot = std::get<BookSnapshot>(reports.at(0).event);
    EXPECT_EQ(snapshot.last_event, 6u);
    std::vector<std::uint64_t> ids;
    for (const auto& order : snapshot.orders) ids.push_back(order.exchange_order_id);
    EXPECT_EQ(ids, (std::vector<std::uint64_t>{2, 3, 1, 5, 4}));
    EXPECT_EQ(snapshot.orders.at(0).remaining_quantity, 3u);
    const auto bytes = protocol::EncodeReport(first.sequence, 0, reports.at(0));
    const auto swapped_bytes = protocol::EncodeReport(swapped.sequence, 0, other.at(0));
    EXPECT_EQ(std::get<std::vector<std::uint8_t>>(bytes), std::get<std::vector<std::uint8_t>>(swapped_bytes));
}

TEST(MatchingEngine, SweepsBestPricesAndFifoBeforeRestingLimitRemainder) {
    for (const auto side : {Side::Buy, Side::Sell}) {
        Session session;
        const bool buying = side == Side::Buy;
        const auto passive = buying ? Side::Sell : Side::Buy;
        const auto best = buying ? 99u : 101u;
        session.Trade(2, Limit(10, passive, 100, 2));
        session.Trade(3, Limit(10, passive, best, 3));
        session.Trade(4, Limit(10, passive, best, 4));
        const auto reports = session.Trade(5, Limit(1, side, 100, 10));
        ASSERT_EQ(reports.size(), 7u);
        EXPECT_EQ(reports[0].recipient, 3u);
        EXPECT_EQ(reports[2].recipient, 4u);
        EXPECT_EQ(reports[4].recipient, 2u);
        for (const auto index : {0, 2, 4}) {
            const auto& maker = std::get<OrderExecution>(reports[index].event);
            const auto& taker = std::get<OrderExecution>(reports[index + 1].event);
            EXPECT_EQ(maker.order.remaining_quantity, 0u);
            EXPECT_EQ(maker.execution_quantity, taker.execution_quantity);
            EXPECT_EQ(taker.execution_price_ticks, index == 4 ? 100u : best);
        }
        EXPECT_EQ(std::get<OrderAccepted>(reports.back().event).order.remaining_quantity, 1u);
        EXPECT_EQ(session.Trade(3, CancelOrder{1})[0].status, Status::OrderNotFound);
        const auto cancelled = session.Trade(5, CancelOrder{1});
        EXPECT_EQ(std::get<OrderCancelled>(cancelled[0].event).cancelled_quantity, 1u);
    }
}

TEST(MatchingEngine, ChecksLimitsBeforeMatchingAndConsumesOnlyAdmittedIds) {
    TradingRules rules;
    rules.min_price = 90;
    rules.max_price = 110;
    rules.max_quantity = 10;
    rules.max_open = 1;
    Session session(rules);
    EXPECT_EQ(session.Trade(2, Limit(1, Side::Buy, 89, 10))[0].status, Status::PriceOutsideCorridor);
    EXPECT_EQ(session.Trade(2, Limit(1, Side::Buy, 90, 11))[0].status, Status::QuantityLimit);
    EXPECT_EQ(session.Trade(2, Limit(1, Side::Buy, 90, 10))[0].status, Status::Accepted);
    EXPECT_EQ(session.Trade(3, Limit(1, Side::Sell, 110, 11))[0].status, Status::QuantityLimit);
    EXPECT_EQ(session.Trade(3, Limit(1, Side::Sell, 110, 1))[0].status, Status::Accepted);
    EXPECT_EQ(session.Trade(2, Limit(2, Side::Buy, 110, 1))[0].status, Status::OrderLimit);
    session.Trade(2, CancelOrder{1});
    EXPECT_EQ(session.Trade(2, Limit(1, Side::Buy, 110, 1))[0].status, Status::DuplicateOrder);
    EXPECT_EQ(session.Trade(2, Limit(2, Side::Buy, 110, 1)).size(), 2u);
}

TEST(MatchingEngine, RejectsOverflowWithoutChangingLevelOrLosingPriority) {
    TradingRules rules;
    rules.max_quantity = std::numeric_limits<std::uint64_t>::max();
    Session session(rules);
    const auto qty = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    EXPECT_EQ(session.Trade(2, Limit(1, Side::Buy, 3, qty))[0].status, Status::QuantityLimit);
    session.Trade(2, Limit(1, Side::Buy, 1, qty));
    session.Trade(2, Limit(2, Side::Buy, 1, qty));
    EXPECT_EQ(session.Trade(2, Limit(3, Side::Buy, 1, 2))[0].status, Status::QuantityLimit);
    EXPECT_EQ(session.Trade(2, Limit(3, Side::Buy, 1, 1))[0].status, Status::Accepted);
    const auto fills = session.Trade(3, Limit(1, Side::Sell, 1, qty));
    ASSERT_EQ(fills.size(), 2u);
    EXPECT_EQ(fills[0].client_order_id, 1u);
}

TEST(MatchingEngine, CloseReportsAreDeterministicAndIdsSurviveReopen) {
    Session session;
    session.Trade(2, Limit(1, Side::Sell, 102, 4));
    session.Trade(3, Limit(1, Side::Buy, 99, 2));
    session.Trade(4, Limit(1, Side::Sell, 101, 3));
    const auto reports = session.Admin(CloseTrading{});
    ASSERT_EQ(reports.size(), 4u);
    EXPECT_EQ(reports[1].recipient, 3u);
    EXPECT_EQ(reports[2].recipient, 4u);
    EXPECT_EQ(reports[3].recipient, 2u);
    EXPECT_EQ(std::get<OrderCancelled>(reports[2].event).reason, CancelReason::TradingClosed);
    EXPECT_EQ(session.Trade(2, Limit(2, Side::Sell, 102, 4))[0].status, Status::TradingClosed);
    session.Admin(OpenTrading{});
    EXPECT_EQ(session.Trade(2, Limit(1, Side::Sell, 102, 4))[0].status, Status::DuplicateOrder);
    auto ioc = Limit(2, Side::Sell, 1, 4);
    ioc.mode = OrderMode::Ioc;
    const auto empty = session.Trade(2, ioc);
    ASSERT_EQ(empty.size(), 1u);
    EXPECT_EQ(std::get<OrderCancelled>(empty[0].event).cancelled_quantity, 4u);
    EXPECT_EQ(session.Trade(2, CancelOrder{2})[0].status, Status::OrderNotFound);
}

TEST(MatchingEngine, PublicEventsReconstructSnapshotsAndReplayWithoutOwnerFields) {
    Session first, swapped;
    std::map<std::uint64_t, PublicOrder> book;
    std::uint64_t last_event = 0;
    const auto apply = [&](std::uint64_t owner, CommandPayload payload, bool admin = false) {
        const auto reports = admin ? first.Admin(payload) : first.Trade(owner, payload);
        const auto other = admin ? swapped.Admin(payload) : swapped.Trade(owner == 2 ? 3 : 2, payload);
        ASSERT_EQ(reports.size(), other.size());
        for (std::size_t i = 0; i < reports.size(); ++i) {
            ASSERT_EQ(reports[i].public_event.has_value(), other[i].public_event.has_value());
            if (!reports[i].public_event) continue;
            const auto& event = *reports[i].public_event;
            EXPECT_EQ(protocol::EncodeBookEvent(event), protocol::EncodeBookEvent(*other[i].public_event));
            EXPECT_EQ(event.number, ++last_event);
            if (event.kind == BookEventKind::Add) {
                EXPECT_FALSE(book.contains(event.order.exchange_order_id));
            } else {
                EXPECT_TRUE(book.contains(event.order.exchange_order_id));
            }
            if (event.order.remaining_quantity) book[event.order.exchange_order_id] = event.order;
            else book.erase(event.order.exchange_order_id);
        }
        const auto state = first.Trade(2, GetBookSnapshot{});
        const auto& snapshot = std::get<BookSnapshot>(state[0].event);
        EXPECT_EQ(snapshot.last_event, last_event);
        ASSERT_EQ(snapshot.orders.size(), book.size());
        for (const auto& order : snapshot.orders) {
            ASSERT_TRUE(book.contains(order.exchange_order_id));
            const auto& actual = book.at(order.exchange_order_id);
            EXPECT_EQ(actual.side, order.side);
            EXPECT_EQ(actual.price_ticks, order.price_ticks);
            EXPECT_EQ(actual.remaining_quantity, order.remaining_quantity);
        }
    };
    apply(2, Limit(10, Side::Buy, 100, 8));
    apply(3, Limit(1, Side::Sell, 99, 3));
    apply(2, Limit(11, Side::Buy, 99, 4));
    apply(3, Limit(2, Side::Sell, 101, 2));
    apply(2, CancelOrder{10});
    apply(2, CancelOrder{10});  // Rejection has no public event.
    apply(1, CloseTrading{}, true);
    EXPECT_TRUE(book.empty());
}

TEST(Protocol, SubscriptionCommandsRequirePublicRoleAndEmptyBodies) {
    for (const CommandPayload payload : {CommandPayload{SubscribeBook{}}, CommandPayload{UnsubscribeBook{}}}) {
        const auto encoded = protocol::EncodeCommand(payload);
        const auto header = protocol::DecodeHeader(encoded.header);
        ASSERT_TRUE(header);
        const auto decoded = protocol::DecodeCommand(*header, {});
        ASSERT_TRUE(decoded);
        EXPECT_EQ(decoded->index(), payload.index());
        EXPECT_TRUE(IsAuthorized(Role::Trader, payload));
        EXPECT_TRUE(IsAuthorized(Role::Observer, payload));
        EXPECT_FALSE(IsAuthorized(Role::Admin, payload));
        auto invalid = encoded.header;
        invalid[3] = 1;
        EXPECT_FALSE(protocol::DecodeHeader(invalid));
    }
}

}  // namespace
}  // namespace ome
