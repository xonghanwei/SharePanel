#pragma once

#include <cstdint>

namespace sc {

#pragma pack(push, 1)
struct MessageBodyGuard {
    std::uint8_t magic[4] = {'S', 'H', 'B', 'G'};
    std::uint8_t endianMark[4] = {0x01, 0x02, 0x03, 0x04};
};
#pragma pack(pop)

static_assert(sizeof(MessageBodyGuard) == 8, "MessageBodyGuard must be 8 bytes");

inline constexpr std::uint8_t kBodyGuardMagic[4] = {'S', 'H', 'B', 'G'};
inline constexpr std::uint8_t kBodyEndianMark[4] = {0x01, 0x02, 0x03, 0x04};

} // namespace sc
