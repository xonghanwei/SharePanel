#pragma once

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/servercatalog/RoomContracts.h"

namespace syncplayer::servercatalog {

// P4：校验通过后的统一消息入口。与帧旁路 tee 互斥：
// 开启该入口的房间由这里执行角色接管，tee 只观察不执行；旧分支原样保留。
class IRoomValidatedIngress {
public:
    virtual ~IRoomValidatedIngress() = default;

    // 返回 true 表示该消息已被房间层接管执行，调用方必须跳过旧分支。
    virtual bool routeValidated(const SessionRef& session,
                                const protocol::Message& message) = 0;
};

} // namespace syncplayer::servercatalog
