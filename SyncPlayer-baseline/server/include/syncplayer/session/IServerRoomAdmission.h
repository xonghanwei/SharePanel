#pragma once

#include <vector>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::session {

// v5.5 连接层向中间层（RoomCatalog）申请/查询房间的出站端口。
// 只涉及房间是否存在与建房上限，不携带任何会话、成员或在线信息：
// 创建条件只看房间数量是否达到 maxRooms。
class IServerRoomAdmission {
public:
    virtual ~IServerRoomAdmission() = default;

    // 房间已存在返回 true；不存在且未达上限则创建后返回 true；达到上限返回 false。
    virtual bool admit(protocol::RoomId roomId) = 0;
    // 在未达上限时分配一个可用房号并创建；返回 0 表示已达上限。
    virtual protocol::RoomId allocateAuto() = 0;
    // 当前房间集合（由 Catalog 持有，按升序）。
    virtual std::vector<protocol::RoomId> roomIds() const = 0;
    virtual bool exists(protocol::RoomId roomId) const = 0;
};

} // namespace syncplayer::session

