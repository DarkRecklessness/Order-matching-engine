#include "../src/gateway.hpp"
#include "../src/reply_budget.hpp"
#include "../src/message_rate.hpp"
#include "ome/bytes.hpp"
#include "ome/accounts.hpp"
#include "ome/bounded_queue.hpp"
#include "ome/matching_engine.hpp"
#include "ome/pipeline.hpp"
#include "ome/protocol.hpp"
#include "ome/security_log.hpp"
#include "ome/wal.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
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

class PartialFillEngine final : public Engine {
public:
    std::vector<Report> Apply(const SequencedCommand& command) override {
        const auto& request = std::get<NewOrder>(command.command.payload);
        if (request.mode == OrderMode::Limit) {
            const ReportedOrder resting{10, request.instrument_id, request.side, request.price_ticks,
                                        request.quantity, request.quantity};
            return {{command.command.actor.id, Status::Accepted, request.client_order_id,
                     OrderAccepted{resting}}};
        }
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
};

TEST(Pipeline, PreservesOrderedPrivateReportsFromEngine) {
    PartialFillEngine engine;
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

TEST(MessageRate, RejectsThenClosesWithoutAffectingAnotherSession) {
    using namespace std::chrono_literals;
    using Decision = MessageRate::Decision;
    const MessageRate::Clock::time_point start{};
    MessageRate sender(start);
    MessageRate peer(start);
    for (int count = 0; count < 1024; ++count) {
        ASSERT_EQ(sender.Receive(start), Decision::Accept);
    }
    for (int count = 0; count < 4; ++count) {
        EXPECT_EQ(sender.Receive(start + 999ms), Decision::Reject);
        EXPECT_EQ(peer.Receive(start + 999ms), Decision::Accept);
    }
    EXPECT_EQ(sender.Receive(start + 999ms), Decision::Close);
    EXPECT_EQ(peer.Receive(start + 999ms), Decision::Accept);
    EXPECT_EQ(sender.Receive(start + 1s), Decision::Accept);
}

TEST(MessageRate, ClosesUnderTenTimesTheConfiguredArrivalRate) {
    using namespace std::chrono_literals;
    using Decision = MessageRate::Decision;
    const MessageRate::Clock::time_point start{};
    MessageRate sender(start);
    MessageRate peer(start);
    constexpr int arrivals_per_second = 10 * 1024;
    int accepted = 0;
    int limited = 0;
    bool closed = false;
    for (int arrival = 0; arrival < arrivals_per_second && !closed; ++arrival) {
        const auto now = start + 1000000us * arrival / arrivals_per_second;
        switch (sender.Receive(now)) {
            case Decision::Accept: ++accepted; break;
            case Decision::Reject: ++limited; break;
            case Decision::Close: closed = true; break;
        }
    }
    EXPECT_TRUE(closed);
    EXPECT_EQ(accepted, 1024);
    EXPECT_EQ(limited, 4);
    EXPECT_EQ(peer.Receive(start + 100ms), Decision::Accept);
}

TEST(ReplyBudget, LimitsBytesAndEntriesIndependentlyAndReusesReleasedSpace) {
    ReplyBudget budget(4 * 1024 * 1024);
    constexpr std::size_t snapshot_bytes = 1024 * 1024;
    for (int i = 0; i < 4; ++i) ASSERT_TRUE(budget.TryReserve(snapshot_bytes));
    EXPECT_FALSE(budget.TryReserve(1));
    for (int i = 0; i < 4; ++i) budget.Release(snapshot_bytes);
    EXPECT_FALSE(budget.TryReserve(4 * snapshot_bytes + 1));
    for (int i = 0; i < 64; ++i) ASSERT_TRUE(budget.TryReserve(25));
    EXPECT_FALSE(budget.TryReserve(25));
    budget.Release(25);
    EXPECT_TRUE(budget.TryReserve(snapshot_bytes));
}

TEST(Gateway, DeliversOrderEventsOverTcpToTheirOwners) {
    TemporaryDirectory directory;
    const auto path = directory.path / "accounts";
    const std::string digest = "66687aadf862bd776c8fc18b8e9f8e20089714856ee233b3902a591d0d5f2925";
    std::ofstream(path) << alice.id << " trader " << digest << '\n' << bob.id << " trader " << digest << '\n';
    const Accounts accounts(path);
    MatchingEngine engine;
    engine.Apply({0, 0, {admin, OpenTrading{}}});
    Pipeline pipeline(engine, directory.path / "commands.wal");
    SecurityLog log;
    asio::io_context io;
    Gateway gateway(io, 0, accounts, pipeline, log);
    gateway.Start();
    std::jthread network([&](std::stop_token token) {
        std::stop_callback stop(token, [&] { io.stop(); });
        io.run();
    });
    std::jthread sequencer([&](std::stop_token token) {
        std::stop_callback stop(token, [&] { pipeline.Stop(); });
        pipeline.RunSequencer();
    });
    std::jthread executor;

    using asio::ip::tcp;
    asio::io_context client_io;
    const tcp::endpoint endpoint(asio::ip::address_v4::loopback(), gateway.Port());
    const auto login = [&](Actor actor) {
        tcp::socket socket(client_io);
        socket.connect(endpoint);
        std::array<std::uint8_t, 44> request{1, 1, 0, 40};
        bytes::Write(std::span(request).subspan<4, 8>(), actor.id);
        asio::write(socket, asio::buffer(request));
        std::array<std::uint8_t, 25> reply;
        asio::read(socket, asio::buffer(reply));
        EXPECT_EQ(reply[1], 128);
        EXPECT_EQ(reply[16], static_cast<std::uint8_t>(Status::LoggedIn));
        return socket;
    };
    auto maker_socket = login(alice);
    auto taker_socket = login(bob);
    const auto submit = [](tcp::socket& socket, const NewOrder& request) {
        const auto frame = protocol::EncodeCommand(request);
        asio::write(socket, asio::buffer(frame.header));
        asio::write(socket, asio::buffer(frame.body));
    };
    const auto read_event = [](tcp::socket& socket, std::uint8_t type, std::uint16_t size) {
        protocol::HeaderBytes header;
        asio::read(socket, asio::buffer(header));
        EXPECT_EQ(header, (protocol::HeaderBytes{1, type, 0, static_cast<std::uint8_t>(size)}));
        std::vector<std::uint8_t> body(bytes::Read<std::uint16_t>(std::span(header).last<2>()));
        asio::read(socket, asio::buffer(body));
        return body;
    };
    // Keep the first snapshot pending until the engine is started explicitly.
    const protocol::HeaderBytes snapshot{1, 7, 0, 0}, subscribe{1, 11, 0, 0};
    asio::write(maker_socket, asio::buffer(snapshot));
    asio::write(maker_socket, asio::buffer(subscribe));
    const auto busy = read_event(maker_socket, 128, 21);
    ASSERT_EQ(busy.size(), 21u);
    EXPECT_EQ(busy[12], static_cast<std::uint8_t>(Status::Busy));
    EXPECT_EQ(bytes::Read<std::uint64_t>(std::span(busy).first<8>()), 0u);
    executor = std::jthread([&](std::stop_token token) {
        std::stop_callback stop(token, [&] { pipeline.Stop(); });
        pipeline.RunEngine([&] { gateway.NotifyResults(); });
    });
    read_event(maker_socket, 135, 8);
    submit(maker_socket, {17, 1, Side::Sell, OrderMode::Limit, 98, 5});
    const auto accepted = read_event(maker_socket, 129, 58);
    ASSERT_EQ(accepted.size(), 58u);
    const auto first = std::span(accepted);
    EXPECT_EQ(bytes::Read<std::uint64_t>(first.first<8>()), 2u);
    EXPECT_EQ(first[12], 13);
    EXPECT_EQ(bytes::Read<std::uint64_t>(first.subspan<13, 8>()), 17u);
    EXPECT_EQ(bytes::Read<std::uint64_t>(first.subspan<21, 8>()), 1u);
    EXPECT_EQ(bytes::Read<std::uint32_t>(first.subspan<29, 4>()), 1u);
    EXPECT_EQ(first[33], 2);
    EXPECT_EQ(bytes::Read<std::uint64_t>(first.subspan<34, 8>()), 98u);
    EXPECT_EQ(bytes::Read<std::uint64_t>(first.subspan<42, 8>()), 5u);
    EXPECT_EQ(bytes::Read<std::uint64_t>(first.last<8>()), 5u);

    submit(taker_socket, {42, 1, Side::Buy, OrderMode::Ioc, 100, 8});
    const auto maker = read_event(maker_socket, 130, 75);
    const auto taker = read_event(taker_socket, 130, 75);
    ASSERT_EQ(maker.size(), 75u);
    ASSERT_EQ(taker.size(), 75u);
    EXPECT_EQ(bytes::Read<std::uint64_t>(std::span(maker).subspan<13, 8>()), 17u);
    EXPECT_EQ(maker.back(), 0);
    const auto fill = std::span(taker);
    EXPECT_EQ(bytes::Read<std::uint64_t>(fill.first<8>()), 3u);
    EXPECT_EQ(bytes::Read<std::uint32_t>(fill.subspan<8, 4>()), 1u);
    EXPECT_EQ(bytes::Read<std::uint64_t>(fill.subspan<13, 8>()), 42u);
    EXPECT_EQ(bytes::Read<std::uint64_t>(fill.subspan<50, 8>()), 3u);
    EXPECT_EQ(bytes::Read<std::uint64_t>(fill.subspan<58, 8>()), 98u);
    EXPECT_EQ(bytes::Read<std::uint64_t>(fill.subspan<66, 8>()), 5u);
    EXPECT_EQ(taker.back(), 1);
    const auto cancelled = read_event(taker_socket, 131, 67);
    ASSERT_EQ(cancelled.size(), 67u);
    EXPECT_EQ(bytes::Read<std::uint32_t>(std::span(cancelled).subspan<8, 4>()), 2u);
    EXPECT_EQ(bytes::Read<std::uint64_t>(std::span(cancelled).subspan<50, 8>()), 0u);
    EXPECT_EQ(bytes::Read<std::uint64_t>(std::span(cancelled).subspan<58, 8>()), 3u);
    EXPECT_EQ(cancelled.back(), 1);
}

TEST(Protocol, SnapshotRequestIsEmptyAndObserverAccessIsReadOnly) {
    const auto request = protocol::EncodeCommand(GetBookSnapshot{});
    EXPECT_EQ(request.header, (protocol::HeaderBytes{1, 7, 0, 0}));
    EXPECT_FALSE(protocol::DecodeHeader({1, 7, 0, 1}));
    EXPECT_FALSE(protocol::DecodeHeader({1, 134, 0, 25}));
    EXPECT_FALSE(protocol::DecodeHeader({1, 135, 0, 8}));
    EXPECT_TRUE(IsAuthorized(Role::Observer, GetBookSnapshot{}));
    EXPECT_FALSE(IsAuthorized(Role::Observer, order));
    EXPECT_FALSE(IsAuthorized(Role::Observer, CancelOrder{42}));
    EXPECT_FALSE(IsAuthorized(Role::Observer, ListOwnOrders{}));
    EXPECT_FALSE(IsAuthorized(Role::Observer, OpenTrading{}));
}

TEST(Protocol, OwnOrdersRequestHasNoOwnerFieldAndRequiresTraderRole) {
    const auto request = protocol::EncodeCommand(ListOwnOrders{});
    EXPECT_EQ(request.header, (protocol::HeaderBytes{1, 6, 0, 0}));
    const auto header = protocol::DecodeHeader(request.header);
    ASSERT_TRUE(header);
    const auto payload = protocol::DecodeCommand(*header, {});
    ASSERT_TRUE(payload);
    EXPECT_TRUE(std::holds_alternative<ListOwnOrders>(*payload));
    EXPECT_TRUE(IsAuthorized(Role::Trader, *payload));
    EXPECT_FALSE(IsAuthorized(Role::Admin, *payload));
    EXPECT_FALSE(protocol::DecodeHeader({1, 6, 0, 8}));
    EXPECT_FALSE(protocol::DecodeHeader({1, 132, 0, 58}));
    EXPECT_FALSE(protocol::DecodeHeader({1, 133, 0, 21}));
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
    EXPECT_FALSE(protocol::DecodeHeader({1, 129, 0, 58}));
    EXPECT_FALSE(protocol::DecodeHeader({1, 130, 0, 75}));
    EXPECT_FALSE(protocol::DecodeHeader({1, 131, 0, 67}));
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

TEST(Protocol, AcceptsOnlyDocumentedRequestHeaders) {
    constexpr std::array<std::pair<int, int>, 13> valid{
        {{1, 40}, {2, 30}, {3, 8}, {4, 0}, {4, 16}, {5, 0}, {6, 0},
         {7, 0}, {8, 28}, {9, 8}, {10, 8}, {11, 0}, {12, 0}}
    };
    for (const auto version : {0, 1, 2, 255}) {
        for (int type = 0; type <= 255; ++type) {
            for (int size = 0; size <= 44; ++size) {
                const protocol::HeaderBytes bytes{
                    static_cast<std::uint8_t>(version), static_cast<std::uint8_t>(type), 0,
                    static_cast<std::uint8_t>(size)
                };
                const auto expected = version == 1 &&
                    std::ranges::find(valid, std::pair{type, size}) != valid.end();
                EXPECT_EQ(protocol::DecodeHeader(bytes).has_value(), expected)
                    << "version=" << version << " type=" << type << " size=" << size;
            }
        }
    }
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

class ReplayRecorder final : public Engine {
public:
    std::vector<Report> Apply(const SequencedCommand& command) override {
        commands.push_back(command);
        return {};
    }

    std::vector<SequencedCommand> commands;
};

void ExpectCommand(const SequencedCommand& actual, const SequencedCommand& expected) {
    EXPECT_EQ(actual.sequence, expected.sequence);
    EXPECT_EQ(actual.unix_time_ns, expected.unix_time_ns);
    EXPECT_EQ(actual.command.actor.id, expected.command.actor.id);
    EXPECT_EQ(actual.command.actor.role, expected.command.actor.role);
    const auto payload = protocol::EncodeCommand(actual.command.payload);
    const auto reference = protocol::EncodeCommand(expected.command.payload);
    EXPECT_EQ(payload.header, reference.header);
    EXPECT_EQ(payload.body, reference.body);
}

TEST(Wal, MatchingReplayRequiresSameRulesAndRejectsLegacyMockJournal) {
    TemporaryDirectory directory;
    const auto path = directory.path / "commands.wal";
    const auto config = directory.path / "rules";
    std::ofstream(config) << "90 110 100 10\n";
    auto rules = TradingRules::Load(config);
    EXPECT_EQ(rules.max_quantity, 100u);
    { Wal journal(path, rules.ReplayKey()); }
    { Wal reopened(path, TradingRules::Load(config).ReplayKey()); }
    ++rules.max_quantity;
    EXPECT_THROW(Wal(path, rules.ReplayKey()), std::runtime_error);
    const auto legacy = directory.path / "mock.wal";
    { Wal journal(legacy); }
    EXPECT_THROW(Wal(legacy, rules.ReplayKey()), std::runtime_error);
    std::ofstream(config) << "90 110 100 10\n2 5 1\n";
    EXPECT_THROW(TradingRules::Load(config), std::runtime_error);
}

TEST(Wal, ReplaysDurableCommandsAndContinuesSequence) {
    TemporaryDirectory directory;
    const auto path = directory.path / "commands.wal";
    {
        ReplayRecorder recorder;
        Wal wal(path);
        EXPECT_EQ(wal.Replay(recorder), 0);
        const std::array commands{
            SequencedCommand{1, 1000, {admin, OpenTrading{}}},
            SequencedCommand{2, 1001, {alice, order}},
        };
        wal.Append(commands);
    }
    {
        ReplayRecorder recorder;
        Wal wal(path);
        EXPECT_EQ(wal.Replay(recorder), 2);
        ASSERT_EQ(recorder.commands.size(), 2u);
        ExpectCommand(recorder.commands[0], {1, 1000, {admin, OpenTrading{}}});
        ExpectCommand(recorder.commands[1], {2, 1001, {alice, order}});
        const std::array cancellation{SequencedCommand{3, 1002, {alice, CancelOrder{42}}}};
        wal.Append(cancellation);
    }
    ReplayRecorder recorder;
    Wal wal(path);
    EXPECT_EQ(wal.Replay(recorder), 3);
    ASSERT_EQ(recorder.commands.size(), 3u);
    ExpectCommand(recorder.commands[2], {3, 1002, {alice, CancelOrder{42}}});
}

TEST(Wal, TrimsOnlyAnIncompleteFinalRecord) {
    TemporaryDirectory directory;
    const auto path = directory.path / "commands.wal";
    std::uintmax_t first_record_end;
    {
        ReplayRecorder recorder;
        Wal wal(path);
        wal.Replay(recorder);
        const std::array open{SequencedCommand{1, 1000, {admin, OpenTrading{}}}};
        wal.Append(open);
        first_record_end = std::filesystem::file_size(path);
        const std::array second{SequencedCommand{2, 1001, {alice, order}}};
        wal.Append(second);
    }
    std::filesystem::resize_file(path, std::filesystem::file_size(path) - 1);
    {
        ReplayRecorder recorder;
        Wal wal(path);
        EXPECT_EQ(wal.Replay(recorder), 1);
        EXPECT_EQ(std::filesystem::file_size(path), first_record_end);
        ASSERT_EQ(recorder.commands.size(), 1u);
        ExpectCommand(recorder.commands[0], {1, 1000, {admin, OpenTrading{}}});
        const std::array close{SequencedCommand{2, 1002, {admin, CloseTrading{}}}};
        wal.Append(close);
    }
    ReplayRecorder recorder;
    Wal wal(path);
    EXPECT_EQ(wal.Replay(recorder), 2);
    ASSERT_EQ(recorder.commands.size(), 2u);
    ExpectCommand(recorder.commands[1], {2, 1002, {admin, CloseTrading{}}});
}

TEST(Wal, ReportsTheFirstMissingOrReorderedSequence) {
    TemporaryDirectory directory;
    const auto path = directory.path / "commands.wal";
    std::uintmax_t header_size;
    std::uintmax_t first_record_end;
    {
        ReplayRecorder recorder;
        Wal wal(path);
        wal.Replay(recorder);
        header_size = std::filesystem::file_size(path);
        const std::array first{SequencedCommand{1, 1000, {admin, OpenTrading{}}}};
        wal.Append(first);
        first_record_end = std::filesystem::file_size(path);
        const std::array tail{
            SequencedCommand{2, 1001, {alice, order}},
            SequencedCommand{3, 1002, {alice, CancelOrder{42}}},
        };
        wal.Append(tail);
    }

    std::ifstream input(path, std::ios::binary);
    const std::string original{std::istreambuf_iterator<char>(input), {}};
    const auto record_size = first_record_end - header_size;
    const auto second_record_end = first_record_end + record_size;
    const auto prefix = original.substr(0, first_record_end);
    const auto second = original.substr(first_record_end, record_size);
    const auto third = original.substr(second_record_end, record_size);
    const auto copy = directory.path / "modified.wal";
    for (const auto& contents : {prefix + third, prefix + third + second}) {
        std::ofstream(copy, std::ios::binary).write(contents.data(), contents.size());
        std::filesystem::permissions(copy, std::filesystem::perms::owner_read |
                                           std::filesystem::perms::owner_write);
        ReplayRecorder recorder;
        Wal wal(copy);
        try {
            wal.Replay(recorder);
            ADD_FAILURE() << "replay continued past a malformed sequence";
        } catch (const std::runtime_error& error) {
            EXPECT_STREQ(error.what(), "invalid WAL record at sequence 2");
        }
        ASSERT_EQ(recorder.commands.size(), 1u);
    }
}

TEST(Wal, RejectsCorruptionAndLocksOutASecondWriter) {
    TemporaryDirectory directory;
    const auto path = directory.path / "commands.wal";
    {
        ReplayRecorder recorder;
        Wal wal(path);
        EXPECT_THROW(Wal{path}, std::system_error);
        wal.Replay(recorder);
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
    ReplayRecorder recorder;
    Wal wal(path);
    EXPECT_THROW(wal.Replay(recorder), std::runtime_error);
}

}  // namespace
}  // namespace ome
