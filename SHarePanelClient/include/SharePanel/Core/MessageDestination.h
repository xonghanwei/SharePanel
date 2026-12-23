#pragma once

#include <cstdint>

namespace sc {

#pragma pack(push, 1)
struct MessageDestination {
    std::uint32_t destinationId = 0;
};
#pragma pack(pop)

static_assert(sizeof(MessageDestination) == 4, "MessageDestination must be 4 bytes");

inline constexpr std::uint32_t kDestinationServerOnly = 0xFFFFFFFFu;
inline constexpr std::uint32_t kDestinationDeviceBegin = 0x00000001u;
inline constexpr std::uint32_t kDestinationDeviceEnd = 0x7FFFFFFFu;
inline constexpr std::uint32_t kDestinationCustomBegin = 0x80000000u;
inline constexpr std::uint32_t kDestinationCustomEnd = 0xFFFFFFFEu;

} // namespace sc
