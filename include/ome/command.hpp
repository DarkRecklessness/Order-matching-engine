#pragma once

#include <cstdint>
#include <optional>
#include <variant>
#include <vector>

namespace ome {

enum class Role : std::uint8_t { Trader = 1, Admin = 2, Observer = 3 };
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

struct PriceCorridor {
    std::uint64_t min_price;
    std::uint64_t max_price;

    bool Valid() const { return min_price != 0 && min_price <= max_price; }
};

struct OpenTrading {
    std::optional<PriceCorridor> corridor{};
};

struct SetLimits {
    PriceCorridor corridor;
    std::uint64_t max_quantity;
    std::uint32_t max_open;
};
struct KillSwitch { std::uint64_t participant_id; };
struct Unblock { std::uint64_t participant_id; };
struct CloseTrading {};
struct ListOwnOrders {};
struct GetBookSnapshot {};
struct SubscribeBook {};
struct UnsubscribeBook {};
using CommandPayload = std::variant<NewOrder, CancelOrder, OpenTrading, CloseTrading, ListOwnOrders, GetBookSnapshot, SetLimits, KillSwitch, Unblock, SubscribeBook, UnsubscribeBook>;

struct Command {
    Actor actor;
    CommandPayload payload;
    // Transport-local generation, deliberately not serialized into the WAL.
    std::uint64_t session_id = 0;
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
    TradingClosed = 9,
    DuplicateOrder = 10,
    OrderNotFound = 11,
    OrderLimit = 12,
    Accepted = 13,
    PriceOutsideCorridor = 14,
    QuantityLimit = 15,
    ParticipantBlocked = 16,
};

enum class LiquidityRole : std::uint8_t { Maker = 0, Taker = 1 };
enum class CancelReason : std::uint8_t { UserRequest = 0, IocRemainder = 1, TradingClosed = 2, KillSwitch = 3 };

// State of the recipient's order immediately after this event.
struct ReportedOrder {
    std::uint64_t exchange_order_id;
    std::uint32_t instrument_id;
    Side side;
    std::uint64_t limit_price_ticks;
    std::uint64_t original_quantity;
    std::uint64_t remaining_quantity;
};

struct OrderAccepted {
    ReportedOrder order;
};

struct OrderExecution {
    ReportedOrder order;
    std::uint64_t execution_price_ticks;
    std::uint64_t execution_quantity;  // This fill only, not the cumulative quantity.
    LiquidityRole liquidity_role;
};

struct OrderCancelled {
    ReportedOrder order;
    std::uint64_t cancelled_quantity;
    CancelReason reason;
};

struct ActiveOrder {
    std::uint64_t client_order_id;
    ReportedOrder order;
};

struct OwnOrders {
    std::vector<ActiveOrder> entries;
};

// Public L3 fields only. Private order/report types must not be used on this wire path.
struct PublicOrder {
    std::uint64_t exchange_order_id;
    Side side;
    std::uint64_t price_ticks;
    std::uint64_t remaining_quantity;
};

struct BookSnapshot {
    std::uint64_t last_event;
    std::vector<PublicOrder> orders;
    bool subscribe = false;
};

enum class BookEventKind : std::uint8_t { Add = 1, Execute = 2, Cancel = 3 };
struct BookEvent {
    std::uint64_t number;
    BookEventKind kind;
    PublicOrder order;
    std::uint64_t execution_quantity = 0;
};
struct SubscriptionStopped {};

struct Report {
    std::uint64_t recipient;
    Status status;
    std::uint64_t client_order_id;
    // Status-only for command acknowledgements and rejections. Successful order
    // events use Status::Accepted and carry only the recipient's order details.
    std::variant<std::monostate, OrderAccepted, OrderExecution, OrderCancelled, OwnOrders, BookSnapshot, SubscriptionStopped> event{};
    std::optional<BookEvent> public_event{};
};

struct CommandResult {
    std::uint64_t sequence;
    std::vector<Report> reports;
    std::uint64_t session_id = 0;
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
    if (std::holds_alternative<GetBookSnapshot>(payload) ||
        std::holds_alternative<SubscribeBook>(payload) ||
        std::holds_alternative<UnsubscribeBook>(payload)) {
        return role == Role::Trader || role == Role::Observer;
    }
    const bool trading_command = std::holds_alternative<NewOrder>(payload) ||
                                 std::holds_alternative<CancelOrder>(payload) ||
                                 std::holds_alternative<ListOwnOrders>(payload);
    return trading_command ? role == Role::Trader : role == Role::Admin;
}

class Engine {
public:
    virtual ~Engine() = default;
    // Receives commands already admitted by the Gateway, live or from the WAL.
    virtual std::vector<Report> Apply(const SequencedCommand& command) = 0;
};

}  // namespace ome
