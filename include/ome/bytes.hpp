#pragma once

#include <concepts>
#include <cstdint>
#include <span>

namespace ome::bytes {

// Callers provide a field of exactly sizeof(T) bytes after validating the frame.
template <std::unsigned_integral T>
T Read(std::span<const std::uint8_t, sizeof(T)> field) {
    T value = 0;
    for (const auto byte : field) {
        value = static_cast<T>((value << 8) | byte);
    }
    return value;
}

template <std::unsigned_integral T>
void Write(std::span<std::uint8_t, sizeof(T)> field, T value) {
    for (auto it = field.rbegin(); it != field.rend(); ++it) {
        *it = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
}

}  // namespace ome::bytes
