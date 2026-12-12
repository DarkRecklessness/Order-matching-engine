#pragma once

#include "ome/command.hpp"

#include <filesystem>
#include <span>
#include <string_view>

namespace ome {

class Wal {
public:
    static constexpr std::size_t max_batch = 32;

    explicit Wal(const std::filesystem::path& path, std::string_view replay_key = {});
    ~Wal();
    Wal(const Wal&) = delete;
    Wal& operator=(const Wal&) = delete;

    std::uint64_t Replay(Engine& engine);
    void Append(std::span<const SequencedCommand> batch);

private:
    std::size_t header_size_;
    int fd_ = -1;
    std::uint64_t last_sequence_ = 0;
    bool recovered_ = false;
};

}  // namespace ome
