#pragma once

#include <cstdint>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::servercatalog {

// v5.6：本房踢人请求。只在本层流转，不跨层、不触发连接关闭、不产生会话层事件。
// connectionId 非 0 时按连接精确定位；为 0 时按 (角色, 会话) 定位本房绑定。
struct RoomKickRequest {
    protocol::RoomId roomId = 0;
    protocol::Role role = protocol::Role::Replica;
    protocol::Guid sessionId{};
    std::uint64_t connectionId = 0;
    std::uint64_t generation = 0;
    protocol::MonoUs atMonoUs = 0;
};

// 本层踢人结果：记录“是否确实摘掉了本房绑定”，只用于本层观测，不外发。
struct RoomKickOutcome {
    protocol::Role role = protocol::Role::Replica;
    protocol::Guid sessionId{};
    std::uint64_t connectionId = 0;
    std::uint64_t generation = 0;
    bool bound = false;
    protocol::MonoUs atMonoUs = 0;
};

} // namespace syncplayer::servercatalog
