#include "ome/accounts.hpp"

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include <charconv>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace ome {

Accounts::Accounts(const std::filesystem::path& path) {
    std::ifstream input(path);
    if (!input) {
        throw std::runtime_error("cannot open accounts file");
    }

    std::string line;
    for (std::size_t line_number = 1; std::getline(input, line); ++line_number) {
        std::istringstream row(line);
        std::string id_text, role, digest, extra;
        if (!(row >> id_text) || id_text.starts_with('#')) {
            continue;
        }
        const auto invalid = [line_number] {
            return std::runtime_error("invalid accounts file at line " + std::to_string(line_number));
        };
        std::uint64_t id{};
        const auto id_end = id_text.data() + id_text.size();
        const auto parsed_id = std::from_chars(id_text.data(), id_end, id);
        Account account{};
        if (parsed_id.ec != std::errc{} || parsed_id.ptr != id_end || id == 0 ||
            !(row >> role >> digest) || row >> extra ||
            (role != "trader" && role != "admin" && role != "observer") ||
            digest.size() != account.token_digest.size() * 2 || accounts_.size() == 256) {
            throw invalid();
        }
        account.role = Role::Trader;
        if (role == "admin") account.role = Role::Admin;
        if (role == "observer") account.role = Role::Observer;
        for (std::size_t i = 0; i < account.token_digest.size(); ++i) {
            const auto* start = digest.data() + i * 2;
            unsigned int byte{};
            const auto parsed_byte = std::from_chars(start, start + 2, byte, 16);
            if (parsed_byte.ec != std::errc{} || parsed_byte.ptr != start + 2) {
                throw invalid();
            }
            account.token_digest[i] = static_cast<std::uint8_t>(byte);
        }
        if (!accounts_.emplace(id, account).second) {
            throw invalid();
        }
    }
    if (input.bad() || accounts_.empty()) {
        throw std::runtime_error("cannot load accounts");
    }
}

bool Accounts::IsTrader(std::uint64_t participant) const {
    const auto account = accounts_.find(participant);
    return account != accounts_.end() && account->second.role == Role::Trader;
}

std::optional<Actor> Accounts::Authenticate(const protocol::Login& login) const {
    const auto account = accounts_.find(login.participant_id);
    if (account == accounts_.end()) {
        return std::nullopt;
    }
    std::array<std::uint8_t, SHA256_DIGEST_LENGTH> digest{};
    if (!SHA256(login.token.data(), login.token.size(), digest.data())) {
        throw std::runtime_error("cannot hash login token");
    }
    if (CRYPTO_memcmp(digest.data(), account->second.token_digest.data(), digest.size()) != 0) {
        return std::nullopt;
    }
    return Actor{login.participant_id, account->second.role};
}

}  // namespace ome
