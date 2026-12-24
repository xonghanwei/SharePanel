#pragma once

#include <cstdint>

#include "syncplayer/protocol/WireCodec.h"

namespace syncplayer::servercatalog {

// v5.5 跨房消息预留接口：房内消息仍由 RoomManager 自己处理；
// 跨房由管家发起 → Catalog 按目标房号转发 → 目标管家入口接收。
// 管家不持有其它房间指针，也不知道对方是谁，只知道目标房号。
enum class RoomInterRoomResult : std::uint8_t {
    Delivered = 0,
    // 目标房不存在（未在 Catalog 登记）。
    TargetNotFound = 1,
    // 目标房存在但未由 Catalog 接管（如正在收尾）。
    TargetNotOwned = 2,
    // 目标管家拒绝接收。
    Rejected = 3,
};

// 跨房消息：发送方（来源房间/角色/会话）、目标房、消息内容与时刻。
struct RoomInterRoomMessage {
    protocol::RoomId sourceRoomId = 0;
    protocol::Role sourceRole = protocol::Role::Host;
    protocol::Guid sourceSessionId{};
    protocol::RoomId targetRoomId = 0;
    protocol::Message payload;
    protocol::MonoUs sentAtMonoUs = 0;
};

// 目标管家入口：在自己的房间内接收并处理跨房消息。
class IRoomInterRoomSink {
public:
    virtual ~IRoomInterRoomSink() = default;
    virtual RoomInterRoomResult onInterRoomMessage(const RoomInterRoomMessage& message) = 0;
};

// 管家发起的跨房出口：由中间层 RoomCatalog 实现并按房号转发。
class IRoomInterRoomChannel {
public:
    virtual ~IRoomInterRoomChannel() = default;
    virtual RoomInterRoomResult sendToRoom(const RoomInterRoomMessage& message) = 0;
};

} // namespace syncplayer::servercatalog
