#include "ome/accounts.hpp"
#include "ome/bounded_queue.hpp"
#include "ome/mock_engine.hpp"
#include "ome/pipeline.hpp"
#include "ome/protocol.hpp"
#include "ome/security_log.hpp"
#include "ome/wal.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace ome {
namespace {

constexpr Actor admin{1, Role::Admin};
constexpr Actor alice{2, Role::Trader};
constexpr Actor bob{3, Role::Trader};
constexpr NewOrder order{42, 1, Side::Buy, OrderMode::Limit, 100, 8};

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        auto pattern = (std::filesystem::temp_directory_path() / "stakan-tests-XXXXXX").string();
        if (!::mkdtemp(pattern.data())) {
            throw std::runtime_error("cannot create test directory");
        }
        path = pattern;
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    std::filesystem::path path;
};

Status Apply(MockEngine& engine, Actor actor, CommandPayload command) {
    return engine.Apply({1, 0, {actor, command}}).at(0).status;
}

TEST(Pipeline, PreservesOrderedPrivateReportsFromEngine) {
    class PartialFillEngine final : public Engine {
    public:
        std::vector<Report> Apply(const SequencedCommand& command) override {
            // Five lots of the incoming eight-lot IOC trade; the rest expires.
            const ReportedOrder maker{10, 1, Side::Sell, 98, 5, 0};
            ReportedOrder taker{11, 1, Side::Buy, 100, 8, 3};
            const auto actor = command.command.actor.id;
            const auto id = ClientOrderId(command.command.payload);
            std::vector<Report> reports{
                {alice.id, Status::Accepted, 17, OrderExecution{maker, 98, 5, LiquidityRole::Maker}},
                {actor, Status::Accepted, id, OrderExecution{taker, 98, 5, LiquidityRole::Taker}},
            };
            taker.remaining_quantity = 0;
            reports.push_back({actor, Status::Accepted, id,
                               OrderCancelled{taker, 3, CancelReason::IocRemainder}});
            return reports;
        }
    } engine;

    TemporaryDirectory temporary;
    Pipeline pipeline(engine, temporary.path / "commands.wal");
    auto ioc = order;
    ioc.mode = OrderMode::Ioc;
    ASSERT_TRUE(pipeline.Submit({bob, ioc}));
    std::jthread sequencer([&] { pipeline.RunSequencer(); });
    pipeline.RunEngine([&] { pipeline.Stop(); });

    const auto result = pipeline.NextResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->sequence, 1u);
    ASSERT_EQ(result->reports.size(), 3u);
    const auto& reports = result->reports;
    EXPECT_EQ(reports[0].recipient, alice.id);
    EXPECT_EQ(reports[0].client_order_id, 17u);
    const auto& maker = std::get<OrderExecution>(reports[0].event);
    EXPECT_EQ(maker.liquidity_role, LiquidityRole::Maker);
    EXPECT_EQ(maker.order.remaining_quantity, 0u);
    EXPECT_EQ(reports[1].recipient, bob.id);
    EXPECT_EQ(reports[1].client_order_id, ioc.client_order_id);
    const auto& taker = std::get<OrderExecution>(reports[1].event);
    EXPECT_EQ(taker.liquidity_role, LiquidityRole::Taker);
    EXPECT_EQ(taker.execution_price_ticks, 98u);
    EXPECT_EQ(taker.execution_quantity, 5u);
    EXPECT_EQ(taker.order.remaining_quantity, 3u);
    EXPECT_EQ(reports[2].recipient, bob.id);
    const auto& cancel = std::get<OrderCancelled>(reports[2].event);
    EXPECT_EQ(cancel.reason, CancelReason::IocRemainder);
    EXPECT_EQ(cancel.cancelled_quantity, 3u);
    EXPECT_EQ(cancel.order.remaining_quantity, 0u);
}

TEST(Protocol, CommandRoundTripUsesBigEndian) {
    const auto frame = protocol::EncodeCommand(order);
    EXPECT_EQ(frame.header, (protocol::HeaderBytes{1, 2, 0, 30}));
    EXPECT_EQ(frame.body[7], 42);
    const auto header = protocol::DecodeHeader(frame.header);
    ASSERT_TRUE(header);
    const auto decoded = protocol::DecodeCommand(*header, frame.body);
    ASSERT_TRUE(decoded);
    const auto& actual = std::get<NewOrder>(*decoded);
    EXPECT_EQ(actual.client_order_id, 42);
    EXPECT_EQ(actual.instrument_id, 1);
    EXPECT_EQ(actual.side, Side::Buy);
    EXPECT_EQ(actual.mode, OrderMode::Limit);
    EXPECT_EQ(actual.price_ticks, 100);
    EXPECT_EQ(actual.quantity, 8);
}

TEST(Protocol, RejectsInvalidHeadersAndBodies) {
    EXPECT_FALSE(protocol::DecodeHeader({2, 2, 0, 30}));
    EXPECT_FALSE(protocol::DecodeHeader({1, 99, 0, 0}));
    EXPECT_FALSE(protocol::DecodeHeader({1, 2, 1, 0}));
    EXPECT_FALSE(protocol::DecodeHeader({1, 128, 0, 21}));
    auto invalid = order;
    invalid.side = static_cast<Side>(99);
    EXPECT_FALSE(protocol::DecodeCommand({protocol::Type::NewOrder, 30},
                                         protocol::EncodeCommand(invalid).body));
    invalid = order;
    invalid.price_ticks = std::numeric_limits<std::uint64_t>::max();
    EXPECT_FALSE(protocol::DecodeCommand({protocol::Type::NewOrder, 30},
                                         protocol::EncodeCommand(invalid).body));
    EXPECT_FALSE(protocol::DecodeCommand({protocol::Type::NewOrder, 30}, {}));
    const std::array<std::uint8_t, 8> zero_id{};
    EXPECT_FALSE(protocol::DecodeCommand({protocol::Type::CancelOrder, 8}, zero_id));
}

TEST(Accounts, CredentialsDetermineIdentityAndRole) {
    TemporaryDirectory directory;
    const auto path = directory.path / "accounts";
    std::ofstream(path) << "7 admin 66687aadf862bd776c8fc18b8e9f8e20089714856ee233b3902a591d0d5f2925\n";
    const Accounts accounts(path);
    protocol::Login login{7, {}};
    const auto actor = accounts.Authenticate(login);
    ASSERT_TRUE(actor);
    EXPECT_EQ(actor->id, 7);
    EXPECT_EQ(actor->role, Role::Admin);
    login.token[0] = 1;
    EXPECT_FALSE(accounts.Authenticate(login));
    EXPECT_FALSE(accounts.Authenticate({8, {}}));
}

TEST(Accounts, DuplicateIdentityFailsStartup) {
    TemporaryDirectory directory;
    const auto path = directory.path / "accounts";
    const std::string account = "7 admin " + std::string(64, '0') + '\n';
    std::ofstream(path) << account << account;
    EXPECT_THROW(Accounts{path}, std::runtime_error);
}

TEST(BoundedQueue, PreservesFifoAndRejectsWhenFullOrClosed) {
    BoundedQueue<int> queue(2);
    EXPECT_TRUE(queue.TryPush(1));
    EXPECT_TRUE(queue.TryPush(2));
    EXPECT_FALSE(queue.TryPush(3));
    EXPECT_EQ(queue.TryPop(), 1);
    queue.Close();
    EXPECT_FALSE(queue.Push(3));
    EXPECT_EQ(queue.Pop(), 2);
    EXPECT_FALSE(queue.Pop());
}

TEST(CommandAuthorization, SeparatesTradingAndAdminCommands) {
    EXPECT_TRUE(IsAuthorized(Role::Trader, order));
    EXPECT_TRUE(IsAuthorized(Role::Trader, CancelOrder{42}));
    EXPECT_FALSE(IsAuthorized(Role::Trader, OpenTrading{}));
    EXPECT_FALSE(IsAuthorized(Role::Trader, CloseTrading{}));
    EXPECT_FALSE(IsAuthorized(Role::Admin, order));
    EXPECT_FALSE(IsAuthorized(Role::Admin, CancelOrder{42}));
    EXPECT_TRUE(IsAuthorized(Role::Admin, OpenTrading{}));
    EXPECT_TRUE(IsAuthorized(Role::Admin, CloseTrading{}));
}

TEST(SecurityLog, RecordsActorAndReasonAndReportsOverflow) {
    SecurityLog log;
    log.Forbidden(alice, protocol::Type::OpenTrading);
    log.SlowClient(bob);
    for (int i = 0; i < 255; ++i) {
        log.Forbidden(admin, protocol::Type::NewOrder);
    }
    log.Close();

    std::ostringstream output;
    log.Run(output);
    const auto text = output.str();
    EXPECT_NE(text.find("security unix_time_ms="), std::string::npos);
    EXPECT_NE(text.find("participant=2 role=trader command=4 reason=forbidden\n"),
              std::string::npos);
    EXPECT_NE(text.find("participant=3 role=trader reason=slow_client\n"), std::string::npos);
    EXPECT_NE(text.find("security dropped_events=1\n"), std::string::npos);
}

TEST(MockEngine, ScopesCancellationToOwner) {
    MockEngine engine;
    EXPECT_EQ(Apply(engine, alice, order), Status::TradingClosed);
    EXPECT_EQ(Apply(engine, admin, OpenTrading{}), Status::MockAccepted);
    EXPECT_EQ(Apply(engine, alice, order), Status::MockAccepted);
    EXPECT_EQ(Apply(engine, bob, CancelOrder{42}), Status::OrderNotFound);
    EXPECT_EQ(Apply(engine, bob, order), Status::MockAccepted);
    EXPECT_EQ(Apply(engine, alice, CancelOrder{42}), Status::MockAccepted);
    EXPECT_EQ(Apply(engine, alice, order), Status::DuplicateOrder);
    EXPECT_EQ(Apply(engine, bob, CancelOrder{42}), Status::MockAccepted);
}

TEST(MockEngine, IocAndClosedSessionLeaveNoActiveOrders) {
    MockEngine engine;
    auto ioc = order;
    ioc.mode = OrderMode::Ioc;
    ioc.client_order_id = 43;
    EXPECT_EQ(Apply(engine, admin, OpenTrading{}), Status::MockAccepted);
    EXPECT_EQ(Apply(engine, alice, order), Status::MockAccepted);
    EXPECT_EQ(Apply(engine, alice, ioc), Status::MockAccepted);
    EXPECT_EQ(Apply(engine, alice, CancelOrder{43}), Status::OrderNotFound);
    EXPECT_EQ(Apply(engine, admin, CloseTrading{}), Status::MockAccepted);
    EXPECT_EQ(Apply(engine, alice, CancelOrder{42}), Status::OrderNotFound);
}

TEST(Wal, ReplaysDurableCommandsAndContinuesSequence) {
    TemporaryDirectory directory;
    const auto path = directory.path / "commands.wal";
    {
        MockEngine engine;
        Wal wal(path);
        EXPECT_EQ(wal.Replay(engine), 0);
        const std::array commands{
            SequencedCommand{1, 1000, {admin, OpenTrading{}}},
            SequencedCommand{2, 1001, {alice, order}},
        };
        wal.Append(commands);
    }
    {
        MockEngine engine;
        Wal wal(path);
        EXPECT_EQ(wal.Replay(engine), 2);
        EXPECT_EQ(Apply(engine, alice, order), Status::DuplicateOrder);
        const std::array cancellation{SequencedCommand{3, 1002, {alice, CancelOrder{42}}}};
        wal.Append(cancellation);
    }
    MockEngine engine;
    Wal wal(path);
    EXPECT_EQ(wal.Replay(engine), 3);
    EXPECT_EQ(Apply(engine, alice, CancelOrder{42}), Status::OrderNotFound);
}

TEST(Wal, TrimsOnlyAnIncompleteFinalRecord) {
    TemporaryDirectory directory;
    const auto path = directory.path / "commands.wal";
    std::uintmax_t first_record_end;
    {
        MockEngine engine;
        Wal wal(path);
        wal.Replay(engine);
        const std::array open{SequencedCommand{1, 1000, {admin, OpenTrading{}}}};
        wal.Append(open);
        first_record_end = std::filesystem::file_size(path);
        const std::array second{SequencedCommand{2, 1001, {alice, order}}};
        wal.Append(second);
    }
    std::filesystem::resize_file(path, std::filesystem::file_size(path) - 1);
    {
        MockEngine engine;
        Wal wal(path);
        EXPECT_EQ(wal.Replay(engine), 1);
        EXPECT_EQ(std::filesystem::file_size(path), first_record_end);
        EXPECT_EQ(Apply(engine, alice, CancelOrder{42}), Status::OrderNotFound);
        const std::array close{SequencedCommand{2, 1002, {admin, CloseTrading{}}}};
        wal.Append(close);
    }
    MockEngine engine;
    Wal wal(path);
    EXPECT_EQ(wal.Replay(engine), 2);
    EXPECT_EQ(Apply(engine, alice, order), Status::TradingClosed);
}

TEST(Wal, RejectsCorruptionAndLocksOutASecondWriter) {
    TemporaryDirectory directory;
    const auto path = directory.path / "commands.wal";
    {
        MockEngine engine;
        Wal wal(path);
        EXPECT_THROW(Wal{path}, std::system_error);
        wal.Replay(engine);
        const std::array commands{
            SequencedCommand{1, 1000, {admin, OpenTrading{}}},
            SequencedCommand{2, 1001, {alice, order}},
        };
        wal.Append(commands);
    }
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(8);
        file.put('\x01');
    }
    MockEngine engine;
    Wal wal(path);
    EXPECT_THROW(wal.Replay(engine), std::runtime_error);
}

}  // namespace
}  // namespace ome
