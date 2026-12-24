#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "syncplayer/servercatalog/RoomState.h"
#include "syncplayer/storage/IRoomStateStore.h"

namespace syncplayer::servercatalog {

inline constexpr std::uint32_t kStateCodecMagic = 0x53505253; // "SPRS"
inline constexpr std::uint16_t kStateCodecVersion = 5;
inline constexpr std::uint16_t kStateCodecVersionMin = 5;
inline constexpr std::uint16_t kMaxDedupEntries = 256;
inline constexpr std::size_t kMaxStatePayloadBytes = 1u << 20;

// 编码失败只可能来自超出字段上限；返回 false 时 out 不保证可用。
bool encodeRoomState(const RoomState& state,
                     const std::deque<DedupEntry>& dedup,
                     std::vector<std::uint8_t>& out);

// 解码失败统一映射为 Corrupt；detail 提供具体原因。
bool decodeRoomState(const std::vector<std::uint8_t>& payload,
                     RoomState& state,
                     std::deque<DedupEntry>& dedup,
                     std::string& detail);

} // namespace syncplayer::servercatalog
