#pragma once

#include <cstddef>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/servercatalog/RoomContracts.h"

namespace syncplayer::servercatalog {

// v5.5 四段链路的上行/控制中继：RoomManager 不直连连接层，
// 由中间层 RoomCatalog 实现本接口并转发给连接层。
// 未注入时管家保持旧路径（hostContext_ 直连）。
class IRoomUplinkRelay {
public:
    virtual ~IRoomUplinkRelay() = default;
    virtual bool relayExecute(protocol::RoomId roomId,
                              const SessionRef& session,
                              const protocol::Message& message) = 0;
    virtual std::size_t relayBroadcast(protocol::RoomId roomId,
                                       const protocol::Message& message,
                                       bool includeHost) = 0;
};

} // namespace syncplayer::servercatalog
