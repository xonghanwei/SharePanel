#pragma once

#include <cstddef>
#include <cstdint>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/servercatalog/RoomContracts.h"

namespace syncplayer::servercatalog {

// 新栈唯一下行出口：由装配层适配会话层实现，房间层只经此发消息，不碰连接对象。
class IServerRoomTransport {
public:
    virtual ~IServerRoomTransport() = default;

    virtual bool send(protocol::RoomId roomId,
                      protocol::Role role,
                      protocol::Guid sessionId,
                      const protocol::Message& message) = 0;
    virtual std::size_t broadcast(protocol::RoomId roomId,
                                  const protocol::Message& message,
                                  bool includeHost) = 0;
    virtual std::size_t broadcastTimecode(protocol::RoomId roomId,
                                          const protocol::Timecode& timecode) = 0;
    virtual bool sendSnapshot(protocol::RoomId roomId,
                              protocol::Role role,
                              protocol::Guid sessionId,
                              const protocol::RoomSnapshot& snapshot,
                              bool supersedePending) = 0;
    // 返回 false 表示关连接未成立（会话不存在/已关闭），调用方需记日志并重试一次。
    virtual bool closeSession(protocol::RoomId roomId,
                              protocol::Role role,
                              protocol::Guid sessionId,
                              TeardownReason reason,
                              bool notifyKicked) = 0;
    virtual protocol::MonoUs nowMonoUs() const = 0;
};

} // namespace syncplayer::servercatalog
