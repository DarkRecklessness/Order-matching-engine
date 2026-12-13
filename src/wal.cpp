#include "ome/wal.hpp"

#include "ome/bytes.hpp"
#include "ome/protocol.hpp"

#include <openssl/sha.h>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace ome {
namespace {

constexpr std::array<std::uint8_t, 8> file_header{'O', 'M', 'E', 'W', 'A', 'L', 1, '\n'};
constexpr std::size_t command_offset = 25;  // sequence, time, actor ID and role
constexpr std::size_t body_offset = command_offset + protocol::header_size;
constexpr std::size_t record_data_size = body_offset + protocol::max_command_size;
constexpr std::size_t record_size = record_data_size + sizeof(std::uint32_t);
using Record = std::array<std::uint8_t, record_size>;

[[noreturn]] void ThrowIoError(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

void ReadAt(int fd, off_t offset, std::span<std::uint8_t> data) {
    while (!data.empty()) {
        const auto count = ::pread(fd, data.data(), data.size(), offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            ThrowIoError("read WAL");
        }
        if (count == 0) {
            throw std::runtime_error("unexpected end of WAL");
        }
        offset += count;
        data = data.subspan(static_cast<std::size_t>(count));
    }
}

void WriteAll(int fd, std::span<const std::uint8_t> data) {
    while (!data.empty()) {
        const auto count = ::write(fd, data.data(), data.size());
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            ThrowIoError("append WAL");
        }
        if (count == 0) {
            throw std::runtime_error("WAL write made no progress");
        }
        data = data.subspan(static_cast<std::size_t>(count));
    }
}

void SyncData(int fd) {
    int result;
    do {
        result = ::fdatasync(fd);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        ThrowIoError("sync WAL");
    }
}

off_t FileSize(int fd) {
    struct stat status {};
    if (::fstat(fd, &status) < 0) {
        ThrowIoError("stat WAL");
    }
    if (!S_ISREG(status.st_mode) || (status.st_mode & 0077) != 0) {
        throw std::runtime_error("WAL must be a regular file accessible only to its owner");
    }
    return status.st_size;
}

void SyncDirectory(const std::filesystem::path& path) {
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    const int fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        ThrowIoError("open WAL directory");
    }
    int result;
    do {
        result = ::fsync(fd);
    } while (result < 0 && errno == EINTR);
    const int error = errno;
    ::close(fd);
    if (result < 0) {
        throw std::system_error(error, std::generic_category(), "sync WAL directory");
    }
}

std::uint32_t Crc32(std::span<const std::uint8_t> data) {
    std::uint32_t crc = 0xffffffffU;
    for (const auto byte : data) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1U) != 0 ? 0xedb88320U : 0U);
        }
    }
    return ~crc;
}

Record Encode(const SequencedCommand& entry) {
    Record record{};
    const auto data = std::span(record);
    bytes::Write(data.first<8>(), entry.sequence);
    bytes::Write(data.subspan<8, 8>(), entry.unix_time_ns);
    bytes::Write(data.subspan<16, 8>(), entry.command.actor.id);
    data[24] = static_cast<std::uint8_t>(entry.command.actor.role);
    const auto command = protocol::EncodeCommand(entry.command.payload);
    std::ranges::copy(command.header, data.subspan<command_offset>().begin());
    std::ranges::copy(command.body, data.subspan<body_offset>().begin());
    bytes::Write(data.last<4>(), Crc32(data.first<record_data_size>()));
    return record;
}

SequencedCommand Decode(const Record& record, std::uint64_t expected) {
    const auto data = std::span(record);
    const auto valid_checksum = bytes::Read<std::uint32_t>(data.last<4>()) ==
                                Crc32(data.first<record_data_size>());
    const auto sequence = bytes::Read<std::uint64_t>(data.first<8>());
    const auto actor_id = bytes::Read<std::uint64_t>(data.subspan<16, 8>());
    const auto role = static_cast<Role>(data[24]);
    protocol::HeaderBytes header_bytes{};
    std::ranges::copy(data.subspan<command_offset, protocol::header_size>(), header_bytes.begin());
    const auto header = protocol::DecodeHeader(header_bytes);
    if (valid_checksum && sequence == expected && actor_id != 0 &&
        (role == Role::Trader || role == Role::Admin || role == Role::Observer) && header &&
        header->size <= protocol::max_command_size) {
        if (auto payload = protocol::DecodeCommand(*header, data.subspan(body_offset, header->size))) {
            return {sequence, bytes::Read<std::uint64_t>(data.subspan<8, 8>()), {Actor{actor_id, role}, *payload}};
        }
    }
    throw std::runtime_error("invalid WAL record at sequence " + std::to_string(expected));
}

}  // namespace

Wal::Wal(const std::filesystem::path& path, std::string_view replay_key) {
    std::vector<std::uint8_t> expected(file_header.begin(), file_header.end());
    if (!replay_key.empty()) {
        expected[6] = 2;
        std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
        if (!SHA256(reinterpret_cast<const unsigned char*>(replay_key.data()), replay_key.size(), digest.data()))
            throw std::runtime_error("cannot hash trading rules");
        expected.insert(expected.end(), digest.begin(), digest.end());
    }
    header_size_ = expected.size();
    fd_ = ::open(path.c_str(), O_RDWR | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd_ < 0) {
        ThrowIoError("open WAL");
    }
    try {
        if (::flock(fd_, LOCK_EX | LOCK_NB) < 0) {
            ThrowIoError("lock WAL");
        }
        if (FileSize(fd_) == 0) {
            WriteAll(fd_, expected);
            SyncData(fd_);
        } else {
            std::vector<std::uint8_t> header(header_size_);
            if (FileSize(fd_) < static_cast<off_t>(header_size_)) throw std::runtime_error("incompatible WAL header");
            ReadAt(fd_, 0, header);
            if (header != expected) {
                throw std::runtime_error("incompatible WAL format or trading rules");
            }
        }
        SyncDirectory(path);
    } catch (...) {
        ::close(fd_);
        throw;
    }
}

Wal::~Wal() {
    ::close(fd_);
}

std::uint64_t Wal::Replay(Engine& engine) {
    if (recovered_) {
        throw std::logic_error("WAL already replayed");
    }
    const auto size = FileSize(fd_);
    auto offset = static_cast<off_t>(header_size_);
    while (size - offset >= static_cast<off_t>(record_size)) {
        Record record{};
        ReadAt(fd_, offset, record);
        const auto entry = Decode(record, last_sequence_ + 1);
        // Queries have no state to restore and historical replies are never delivered.
        if (!std::holds_alternative<ListOwnOrders>(entry.command.payload) &&
            !std::holds_alternative<SubscribeBook>(entry.command.payload) &&
            !std::holds_alternative<UnsubscribeBook>(entry.command.payload) &&
            !std::holds_alternative<GetBookSnapshot>(entry.command.payload)) {
            engine.Apply(entry);
        }
        last_sequence_ = entry.sequence;
        offset += record_size;
    }
    if (offset != size) {
        if (::ftruncate(fd_, offset) < 0) {
            ThrowIoError("truncate incomplete WAL record");
        }
    }
    // Complete records may have survived a process crash only in the kernel cache.
    SyncData(fd_);
    recovered_ = true;
    return last_sequence_;
}

void Wal::Append(std::span<const SequencedCommand> batch) {
    if (!recovered_ || batch.size() > max_batch) {
        throw std::logic_error("invalid WAL append");
    }
    if (batch.empty()) {
        return;
    }
    std::array<std::uint8_t, record_size * max_batch> data;
    auto end = data.begin();
    auto sequence = last_sequence_;
    for (const auto& entry : batch) {
        if (sequence == std::numeric_limits<std::uint64_t>::max() || entry.sequence != sequence + 1) {
            throw std::logic_error("non-contiguous WAL append");
        }
        sequence = entry.sequence;
        const auto record = Encode(entry);
        end = std::ranges::copy(record, end).out;
    }
    WriteAll(fd_, std::span(data.begin(), end));
    SyncData(fd_);
    last_sequence_ = sequence;
}

}  // namespace ome
