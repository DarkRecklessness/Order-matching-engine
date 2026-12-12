#pragma once

#include "ome/command.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace ome::protocol {

inline constexpr std::uint8_t version = 1;
inline constexpr std::size_t header_size = 4;
inline constexpr std::size_t token_size = 32;
inline constexpr std::size_t login_size = 8 + token_size;
inline constexpr std::size_t max_command_size = 30;
inline constexpr std::size_t reply_size = 21;

enum class Type : std::uint8_t {
    Login = 1,
    NewOrder = 2,
    CancelOrder = 3,
    OpenTrading = 4,
    CloseTrading = 5,
    ListOwnOrders = 6,
    GetBookSnapshot = 7,
    SetLimits = 8,
    KillSwitch = 9,
    Unblock = 10,
    SubscribeBook = 11,
    UnsubscribeBook = 12,
    Reply = 128,
    AcceptedReport = 129,
    ExecutionReport = 130,
    CancelledReport = 131,
    ActiveOrderRow = 132,
    OwnOrdersEnd = 133,
    BookRow = 134,
    BookEnd = 135,
    BookUpdate = 136,
};

using HeaderBytes = std::array<std::uint8_t, header_size>;
using Token = std::array<std::uint8_t, token_size>;
inline constexpr std::size_t reported_order_size = 8 + 4 + 1 + 8 + 8 + 8;
inline constexpr std::size_t accepted_size = reply_size + reported_order_size;
inline constexpr std::size_t execution_size = accepted_size + 8 + 8 + 1;
inline constexpr std::size_t cancelled_size = accepted_size + 8 + 1;

struct ReplyFrame {
    std::array<std::uint8_t, header_size + execution_size> bytes{};
    std::size_t size;
};

struct Header {
    Type type;
    std::uint16_t size;
};

struct Login {
    std::uint64_t participant_id;
    Token token;
};

struct EncodedCommand {
    HeaderBytes header{};
    std::array<std::uint8_t, max_command_size> body{};
};

std::optional<Header> DecodeHeader(HeaderBytes bytes);
std::optional<Login> DecodeLogin(std::span<const std::uint8_t> body);
std::optional<CommandPayload> DecodeCommand(Header header, std::span<const std::uint8_t> body);
EncodedCommand EncodeCommand(const CommandPayload& payload);
ReplyFrame EncodeReply(std::uint64_t sequence, std::uint32_t index, Status status,
                       std::uint64_t client_order_id = 0);

// Keep ordinary replies inline; a list is a single queued write of multiple wire frames.
using OutboundMessage = std::variant<ReplyFrame, std::vector<std::uint8_t>>;
OutboundMessage EncodeReport(std::uint64_t sequence, std::uint32_t index, const Report& report);
std::vector<std::uint8_t> EncodeBookEvent(const BookEvent& event);

}  // namespace ome::protocol
