#pragma once

#include <cstdint>
#include <variant>
#include <vector>

namespace ome {

enum class Role : std::uint8_t { Trader = 1, Admin = 2 };
enum class Side : std::uint8_t { Buy = 1, Sell = 2 };
enum class OrderMode : std::uint8_t { Limit = 1, Ioc = 2 };

struct Actor {
    std::uint64_t id;
    Role role;
};

struct NewOrder {
    std::uint64_t client_order_id;
    std::uint32_t instrument_id;
    Side side;
    OrderMode mode;
    std::uint64_t price_ticks;
    std::uint64_t quantity;
};

struct CancelOrder {
    std::uint64_t client_order_id;
};

struct OpenTrading {};
struct CloseTrading {};
using CommandPayload = std::variant<NewOrder, CancelOrder, OpenTrading, CloseTrading>;

struct Command {
    Actor actor;
    CommandPayload payload;
};

struct SequencedCommand {
    std::uint64_t sequence;
    std::uint64_t unix_time_ns;
    Command command;
};

enum class Status : std::uint8_t {
    LoggedIn = 1,
    InvalidMessage = 2,
    NotAuthenticated = 3,
    Forbidden = 4,
    Busy = 5,
    RateLimited = 6,
    LoginFailed = 7,
    MockAccepted = 8,
    TradingClosed = 9,
    DuplicateOrder = 10,
    OrderNotFound = 11,
    OrderLimit = 12,
};

// Тут, когда размокаем ядро, Report должен нормально писать, что было 5 штук из 8 продано и тд
struct Report {
    std::uint64_t recipient;
    Status status;
    std::uint64_t client_order_id;
};

struct CommandResult {
    std::uint64_t sequence;
    std::vector<Report> reports;
};

inline std::uint64_t ClientOrderId(const CommandPayload& payload) {
    if (const auto* order = std::get_if<NewOrder>(&payload)) {
        return order->client_order_id;
    }
    if (const auto* cancel = std::get_if<CancelOrder>(&payload)) {
        return cancel->client_order_id;
    }
    return 0;
}

inline bool IsAuthorized(Role role, const CommandPayload& payload) {
    const bool trading_command = std::holds_alternative<NewOrder>(payload) ||
                                 std::holds_alternative<CancelOrder>(payload);
    return trading_command ? role == Role::Trader : role == Role::Admin;
}

class Engine {
public:
    virtual ~Engine() = default;
    // Receives commands already admitted by the Gateway, live or from the WAL.
    virtual std::vector<Report> Apply(const SequencedCommand& command) = 0;
};

}  // namespace ome
