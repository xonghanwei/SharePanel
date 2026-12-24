#pragma once

namespace syncplayer::servercore {

// 服务端调参开关：统一从环境变量解析，窗口不再读取环境变量、不再判断开关。
struct ServerFeatureGates {
    // 会话层房间创建策略（SP_ROOM_RUNTIME_CREATE）。
    bool runtimeRoomCreation = false;

    // Follow / Sync-Lock 调参；-1 表示未设置。
    int syncStrictness = -1;
    double followJoinWindowSec = -1.0;
    double followInterRoundWindowSec = -1.0;
    int followStartLeadMs = -1;

    static ServerFeatureGates fromEnvironment();
};

} // namespace syncplayer::servercore
