#pragma once

#include "ome/protocol.hpp"

#include <filesystem>
#include <optional>
#include <unordered_map>

namespace ome {

class Accounts {
public:
    explicit Accounts(const std::filesystem::path& path);
    bool IsTrader(std::uint64_t participant) const;
    std::optional<Actor> Authenticate(const protocol::Login& login) const;

private:
    struct Account {
        Role role;
        std::array<std::uint8_t, 32> token_digest;
    };

    std::unordered_map<std::uint64_t, Account> accounts_;
};

}  // namespace ome
