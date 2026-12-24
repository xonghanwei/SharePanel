#pragma once

#include <cstdint>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::session {

// 单个会话的连接层只读存活快照（v5.5 拉取式）。
// has* 为 false 表示“从未收到”，为 true 时对应时间才有效；
// 这样可区分“从未收到”与“很久以前收到”。
struct ServerSessionLiveness {
    protocol::RoomId roomId = 0;
    protocol::Role role = protocol::Role::Replica;
    protocol::Guid sessionId{};
    // 当前绑定代际；0 表示无绑定记录（已重建/不存在时由查询方按需忽略）。
    std::uint64_t generation = 0;
    bool online = false;
    bool hasHeartbeat = false;
    protocol::MonoUs lastHeartbeatMonoUs = 0;
    bool hasActivity = false;
    protocol::MonoUs lastActivityMonoUs = 0;
};

// 连接层只读查询出口：房间管理者需要判断时主动拉取，不依赖被喂节拍。
// 数据全部来自连接层已有的会话登记、心跳与上行活动时间，不另存一份。
class IServerLivenessQuery {
public:
    virtual ~IServerLivenessQuery() = default;

    // 连接层当前单调时刻；房间管理者用它做对时，不自己维护计时。
    virtual protocol::MonoUs nowMonoUs() const = 0;
    // 按房间+角色+会话标识查询；返回 false 表示连接层没有该会话的任何记录。
    virtual bool querySession(protocol::RoomId roomId,
                              protocol::Role role,
                              protocol::Guid sessionId,
                              ServerSessionLiveness& out) const = 0;
    // 按房间枚举当前登记的全部会话（含离线记录，online 字段区分）。
    virtual std::vector<ServerSessionLiveness> queryRoom(protocol::RoomId roomId) const = 0;
};

} // namespace syncplayer::session

