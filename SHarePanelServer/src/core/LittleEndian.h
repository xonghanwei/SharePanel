#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace sc::detail {

template <typename T>
void writeLe(std::uint8_t* dst, T value) {
    static_assert(std::is_unsigned_v<T>, "writeLe requires unsigned type");
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        dst[i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu);
    }
}

template <typename T>
T readLe(const std::uint8_t* src) {
    static_assert(std::is_unsigned_v<T>, "readLe requires unsigned type");
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        value |= static_cast<T>(src[i]) << (i * 8);
    }
    return value;
}

} // namespace sc::detail
