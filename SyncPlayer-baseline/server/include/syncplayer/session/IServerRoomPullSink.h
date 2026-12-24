#pragma once

namespace syncplayer::session {

// v5.5 拉取式节拍：连接层每拍只发一个“可以拉了”的信号，不带时间与状态；
// 房间管理者收到后主动向 IServerLivenessQuery 拉取时刻与存活数据再决定。
// 未安装时连接层不调用，房间层继续走编排层 onTick 旧路径。
class IServerRoomPullSink {
public:
    virtual ~IServerRoomPullSink() = default;
    virtual void onRoomPull() = 0;
};

} // namespace syncplayer::session

