#pragma once

#include <cstdint>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::servercatalog {

// v5.6：管家层只消费的“会话已结束/已离开”事件。
// 与 session::RoomSessionEvent 的差别：不带原因、不带心跳/存活快照。
// generation 只用于身份对账（丢弃过期事件、避免误伤重建后的新绑定），不是心跳字段。
struct RoomSessionEnded {
    protocol::RoomId roomId = 0;
    protocol::Role role = protocol::Role::Replica;
    protocol::Guid sessionId{};
    std::uint64_t generation = 0;
    protocol::MonoUs atMonoUs = 0;
};

// 新接口：会话层只向管家层投递“该会话已结束”，由管家据此释放本房绑定、复位镜像。
// 心跳间隔、超时判定、在线/离线语义全部留在会话层，管家不查询、不复制。
class IRoomSessionEndedSink {
public:
    virtual ~IRoomSessionEndedSink() = default;
    virtual void onRoomSessionEnded(const RoomSessionEnded& event) = 0;
};

} // namespace syncplayer::servercatalog
