#include "Crc32C.h"

#include <array>

namespace sc::detail {
namespace {

const std::array<std::uint32_t, 256>& table() {
    static const auto t = [] {
        std::array<std::uint32_t, 256> values{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t crc = i;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 1u) ? (0x82F63B78u ^ (crc >> 1)) : (crc >> 1);
            }
            values[i] = crc;
        }
        return values;
    }();
    return t;
}

} // namespace

std::uint32_t crc32c(const Bytes& data) {
    std::uint32_t crc = 0xFFFFFFFFu;
    const auto& t = table();
    for (std::uint8_t byte : data) {
        crc = t[(crc ^ byte) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

} // namespace sc::detail
