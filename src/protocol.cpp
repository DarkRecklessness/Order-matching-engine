#include "ome/protocol.hpp"

#include "ome/bytes.hpp"

#include <algorithm>
#include <limits>

namespace ome::protocol {
namespace {

inline constexpr std::size_t cancel_size = 8;

constexpr std::size_t corridor_size = 16;
constexpr std::size_t limits_size = corridor_size + 8 + 4;

bool ValidRequestSize(Type type, std::size_t size) {
    switch (type) {
        case Type::Login: return size == login_size;
        case Type::NewOrder: return size == max_command_size;
        case Type::CancelOrder: return size == cancel_size;
        case Type::KillSwitch:
        case Type::Unblock: return size == sizeof(std::uint64_t);
        case Type::SetLimits: return size == limits_size;
        case Type::OpenTrading: return size == 0 || size == corridor_size;
        case Type::CloseTrading:
        case Type::ListOwnOrders:
        case Type::SubscribeBook:
        case Type::UnsubscribeBook:
        case Type::GetBookSnapshot: return size == 0;
        default: return false;
    }
}

PriceCorridor ReadCorridor(std::span<const std::uint8_t> body) {
    return {bytes::Read<std::uint64_t>(body.first<8>()), bytes::Read<std::uint64_t>(body.subspan<8, 8>())};
}

void WriteCorridor(std::span<std::uint8_t> body, PriceCorridor corridor) {
    bytes::Write(body.first<8>(), corridor.min_price);
    bytes::Write(body.subspan<8, 8>(), corridor.max_price);
}

HeaderBytes EncodeHeader(Type type, std::uint16_t size) {
    HeaderBytes header{version, static_cast<std::uint8_t>(type), 0, 0};
    bytes::Write(std::span(header).last<2>(), size);
    return header;
}

}  // namespace

std::optional<Header> DecodeHeader(HeaderBytes header) {
    const auto type = static_cast<Type>(header[1]);
    const auto size = bytes::Read<std::uint16_t>(std::span(header).last<2>());
    if (header[0] != version || !ValidRequestSize(type, size)) {
        return std::nullopt;
    }
    return Header{type, size};
}

std::optional<Login> DecodeLogin(std::span<const std::uint8_t> body) {
    if (body.size() != login_size) {
        return std::nullopt;
    }
    Login login{bytes::Read<std::uint64_t>(body.first<8>()), {}};
    std::ranges::copy(body.last<token_size>(), login.token.begin());
    return login;
}

std::optional<CommandPayload> DecodeCommand(Header header, std::span<const std::uint8_t> body) {
    if (body.size() != header.size || !ValidRequestSize(header.type, header.size)) {
        return std::nullopt;
    }
    switch (header.type) {
        case Type::NewOrder: {
            const NewOrder order{
                bytes::Read<std::uint64_t>(body.first<8>()),
                bytes::Read<std::uint32_t>(body.subspan<8, 4>()),
                static_cast<Side>(body[12]),
                static_cast<OrderMode>(body[13]),
                bytes::Read<std::uint64_t>(body.subspan<14, 8>()),
                bytes::Read<std::uint64_t>(body.last<8>()),
            };
            constexpr auto max_value = std::numeric_limits<std::int64_t>::max();
            if (order.client_order_id == 0 || order.instrument_id != 1 ||
                (order.side != Side::Buy && order.side != Side::Sell) ||
                (order.mode != OrderMode::Limit && order.mode != OrderMode::Ioc) ||
                order.price_ticks == 0 || order.price_ticks > max_value ||
                order.quantity == 0 || order.quantity > max_value) {
                return std::nullopt;
            }
            return order;
        }
        case Type::CancelOrder: {
            const auto id = bytes::Read<std::uint64_t>(body.first<8>());
            if (id == 0) {
                return std::nullopt;
            }
            return CancelOrder{id};
        }
        case Type::KillSwitch:
        case Type::Unblock: {
            const auto target = bytes::Read<std::uint64_t>(body.first<8>());
            if (target == 0) return std::nullopt;
            if (header.type == Type::KillSwitch) return KillSwitch{target};
            return Unblock{target};
        }
        case Type::OpenTrading: {
            if (body.empty()) return OpenTrading{};
            const auto corridor = ReadCorridor(body);
            if (!corridor.Valid()) return std::nullopt;
            return OpenTrading{corridor};
        }
        case Type::SetLimits: {
            const auto corridor = ReadCorridor(body);
            if (!corridor.Valid()) return std::nullopt;
            return SetLimits{corridor, bytes::Read<std::uint64_t>(body.subspan<16, 8>()),
                             bytes::Read<std::uint32_t>(body.last<4>())};
        }
        case Type::CloseTrading: return CloseTrading{};
        case Type::ListOwnOrders: return ListOwnOrders{};
        case Type::GetBookSnapshot: return GetBookSnapshot{};
        case Type::SubscribeBook: return SubscribeBook{};
        case Type::UnsubscribeBook: return UnsubscribeBook{};
        case Type::Login:
        case Type::Reply:
        case Type::AcceptedReport:
        case Type::ExecutionReport:
        case Type::CancelledReport:
        case Type::ActiveOrderRow:
        case Type::OwnOrdersEnd:
        case Type::BookRow:
        case Type::BookEnd:
        case Type::BookUpdate: return std::nullopt;
    }
    return std::nullopt;
}

EncodedCommand EncodeCommand(const CommandPayload& payload) {
    EncodedCommand result;
    const auto body = std::span(result.body);
    if (const auto* order = std::get_if<NewOrder>(&payload)) {
        result.header = EncodeHeader(Type::NewOrder, max_command_size);
        bytes::Write(body.first<8>(), order->client_order_id);
        bytes::Write(body.subspan<8, 4>(), order->instrument_id);
        body[12] = static_cast<std::uint8_t>(order->side);
        body[13] = static_cast<std::uint8_t>(order->mode);
        bytes::Write(body.subspan<14, 8>(), order->price_ticks);
        bytes::Write(body.last<8>(), order->quantity);
    } else if (const auto* cancel = std::get_if<CancelOrder>(&payload)) {
        result.header = EncodeHeader(Type::CancelOrder, cancel_size);
        bytes::Write(body.first<8>(), cancel->client_order_id);
    } else if (const auto* kill = std::get_if<KillSwitch>(&payload)) {
        result.header = EncodeHeader(Type::KillSwitch, 8);
        bytes::Write(body.first<8>(), kill->participant_id);
    } else if (const auto* unblock = std::get_if<Unblock>(&payload)) {
        result.header = EncodeHeader(Type::Unblock, 8);
        bytes::Write(body.first<8>(), unblock->participant_id);
    } else if (const auto* limits = std::get_if<SetLimits>(&payload)) {
        result.header = EncodeHeader(Type::SetLimits, limits_size);
        WriteCorridor(body, limits->corridor);
        bytes::Write(body.subspan<16, 8>(), limits->max_quantity);
        bytes::Write(body.subspan<24, 4>(), limits->max_open);
    } else if (const auto* open = std::get_if<OpenTrading>(&payload)) {
        result.header = EncodeHeader(Type::OpenTrading, open->corridor ? corridor_size : 0);
        if (open->corridor) WriteCorridor(body, *open->corridor);
    } else if (std::holds_alternative<SubscribeBook>(payload)) {
        result.header = EncodeHeader(Type::SubscribeBook, 0);
    } else if (std::holds_alternative<UnsubscribeBook>(payload)) {
        result.header = EncodeHeader(Type::UnsubscribeBook, 0);
    } else if (std::holds_alternative<GetBookSnapshot>(payload)) {
        result.header = EncodeHeader(Type::GetBookSnapshot, 0);
    } else if (std::holds_alternative<ListOwnOrders>(payload)) {
        result.header = EncodeHeader(Type::ListOwnOrders, 0);
    } else {
        result.header = EncodeHeader(Type::CloseTrading, 0);
    }
    return result;
}

namespace {

ReplyFrame MakeReply(Type type, std::uint16_t size, std::uint64_t sequence, std::uint32_t index,
                     Status status, std::uint64_t client_order_id) {
    ReplyFrame frame{{}, header_size + size};
    std::ranges::copy(EncodeHeader(type, size), frame.bytes.begin());
    const auto body = std::span(frame.bytes).subspan<header_size, reply_size>();
    bytes::Write(body.first<8>(), sequence);
    bytes::Write(body.subspan<8, 4>(), index);
    body[12] = static_cast<std::uint8_t>(status);
    bytes::Write(body.last<8>(), client_order_id);
    return frame;
}

void WriteOrder(ReplyFrame& frame, const ReportedOrder& order) {
    const auto body = std::span(frame.bytes).subspan<header_size + reply_size, reported_order_size>();
    bytes::Write(body.first<8>(), order.exchange_order_id);
    bytes::Write(body.subspan<8, 4>(), order.instrument_id);
    body[12] = static_cast<std::uint8_t>(order.side);
    bytes::Write(body.subspan<13, 8>(), order.limit_price_ticks);
    bytes::Write(body.subspan<21, 8>(), order.original_quantity);
    bytes::Write(body.last<8>(), order.remaining_quantity);
}

}  // namespace

ReplyFrame EncodeReply(std::uint64_t sequence, std::uint32_t index, Status status,
                       std::uint64_t client_order_id) {
    return MakeReply(Type::Reply, reply_size, sequence, index, status, client_order_id);
}

OutboundMessage EncodeReport(std::uint64_t sequence, std::uint32_t index, const Report& report) {
    const auto order_frame = [&](Type type, std::uint16_t size, const ReportedOrder& order) {
        auto frame = MakeReply(type, size, sequence, index, report.status, report.client_order_id);
        WriteOrder(frame, order);
        return frame;
    };
    if (const auto* accepted = std::get_if<OrderAccepted>(&report.event)) {
        return order_frame(Type::AcceptedReport, accepted_size, accepted->order);
    }
    if (const auto* fill = std::get_if<OrderExecution>(&report.event)) {
        auto frame = order_frame(Type::ExecutionReport, execution_size, fill->order);
        const auto tail = std::span(frame.bytes).subspan<header_size + accepted_size>();
        bytes::Write(tail.first<8>(), fill->execution_price_ticks);
        bytes::Write(tail.subspan<8, 8>(), fill->execution_quantity);
        tail[16] = static_cast<std::uint8_t>(fill->liquidity_role);
        return frame;
    }
    if (const auto* cancel = std::get_if<OrderCancelled>(&report.event)) {
        auto frame = order_frame(Type::CancelledReport, cancelled_size, cancel->order);
        const auto tail = std::span(frame.bytes).subspan<header_size + accepted_size>();
        bytes::Write(tail.first<8>(), cancel->cancelled_quantity);
        tail[8] = static_cast<std::uint8_t>(cancel->reason);
        return frame;
    }
    if (const auto* snapshot = std::get_if<BookSnapshot>(&report.event)) {
        constexpr std::size_t row_size = 8 + 1 + 8 + 8;
        constexpr std::size_t row_frame = header_size + row_size;
        const auto row_header = EncodeHeader(Type::BookRow, row_size);
        std::vector<std::uint8_t> message(snapshot->orders.size() * row_frame + header_size + 8);
        auto out = std::span(message);
        for (const auto& order : snapshot->orders) {
            std::ranges::copy(row_header, out.begin());
            const auto body = out.subspan<header_size, row_size>();
            bytes::Write(body.first<8>(), order.exchange_order_id);
            body[8] = static_cast<std::uint8_t>(order.side);
            bytes::Write(body.subspan<9, 8>(), order.price_ticks);
            bytes::Write(body.last<8>(), order.remaining_quantity);
            out = out.subspan(row_frame);
        }
        std::ranges::copy(EncodeHeader(Type::BookEnd, 8), out.begin());
        bytes::Write(out.last<8>(), snapshot->last_event);
        return message;
    }
    if (const auto* orders = std::get_if<OwnOrders>(&report.event)) {
        std::vector<std::uint8_t> message;
        message.reserve(orders->entries.size() * (header_size + accepted_size) + header_size + reply_size);
        const auto append = [&](const ReplyFrame& frame) {
            message.insert(message.end(), frame.bytes.begin(), frame.bytes.begin() + frame.size);
        };
        for (const auto& entry : orders->entries) {
            auto frame = MakeReply(Type::ActiveOrderRow, accepted_size, sequence, index++, report.status,
                                   entry.client_order_id);
            WriteOrder(frame, entry.order);
            append(frame);
        }
        append(MakeReply(Type::OwnOrdersEnd, reply_size, sequence, index, report.status, 0));
        return message;
    }
    return EncodeReply(sequence, index, report.status, report.client_order_id);
}

std::vector<std::uint8_t> EncodeBookEvent(const BookEvent& event) {
    constexpr std::size_t size = 8 + 1 + 8 + 1 + 8 + 8 + 8;
    std::vector<std::uint8_t> frame(header_size + size);
    std::ranges::copy(EncodeHeader(Type::BookUpdate, size), frame.begin());
    const auto body = std::span(frame).subspan(header_size);
    bytes::Write(body.first<8>(), event.number);
    body[8] = static_cast<std::uint8_t>(event.kind);
    bytes::Write(body.subspan<9, 8>(), event.order.exchange_order_id);
    body[17] = static_cast<std::uint8_t>(event.order.side);
    bytes::Write(body.subspan<18, 8>(), event.order.price_ticks);
    bytes::Write(body.subspan<26, 8>(), event.order.remaining_quantity);
    bytes::Write(body.subspan<34, 8>(), event.execution_quantity);
    return frame;
}

}  // namespace ome::protocol
