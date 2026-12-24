#pragma once

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::session {

// v5.5 连接层节拍出口（灰度）：连接层产出的一拍直接分发给房间管理者，
// 由房间管理者驱动本房镜像/时间码/控制下发与交接台账超时。
// 未安装时连接层不调用，房间层继续走编排层的 onTick 旧路径。
class IServerRoomTickSink {
public:
    virtual ~IServerRoomTickSink() = default;
    virtual void onRoomTick(protocol::MonoUs nowMonoUs) = 0;
};

} // namespace syncplayer::session

