#pragma once

#include <QString>

#include <vector>

#include "UiKind.h"
#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::servercore {

// 服务端启动参数：由 main 从命令行 / ini 解析后一次性交给核心对象。
// 窗口不再接收、不再保存这些参数，只从只读视图读取实际生效值。
struct ServerConfig {
    // UI 实现选择：headless / widgets / qml / web，默认保持现有 Widgets 行为。
    serverui::UiKind uiKind = serverui::UiKind::Widgets;
    quint16 port = 19100;
    quint16 filePort = 9900;
    std::vector<protocol::RoomId> roomIds;
    QString bindAddress;
    QString materialPath;
    QString materialDir;
    quint16 adminPort = 0;
    QString adminBindAddress = QStringLiteral("127.0.0.1");
    QString adminToken;
    // Web UI HTTP 承载端口；0=禁用。根对象只按配置装配，不碰界面逻辑。
    quint16 uiHttpPort = 0;
    QString uiHttpBindAddress = QStringLiteral("127.0.0.1");
    QString nodeId = QStringLiteral("node-1");
    quint16 maxRooms = 4;
    quint16 maxHostsPerRoom = 1;
    quint16 maxReplicasPerRoom = 5;
    // 每房总人数上限（含主播）；默认 6，与 maxReplicasPerRoom + 1 对应。
    quint16 maxMembersPerRoom = 6;
    // Follow 首窗时长（秒）：主播加入开窗，分播每次加入重置；0=不限制。
    quint16 followJoinWindowSec = 30;
    // Follow 加载回执重问间隔（秒）；0=不限制。
    quint16 followLoadAckTimeoutSec = 3;
    // Follow 开播后播放回执时限（秒）；0=不限制。
    quint16 followPlayingAckTimeoutSec = 3;
    // Follow 轮间进房窗口（秒），与轮间窗口共用；默认 1。
    quint16 followInterRoundWindowSec = 10;
    int discoveryBroadcastIntervalMs = 2000;
    // 独立 sp_fileserver 的 UDP 刷新控制地址。
    QString fileserverUdpHost = QStringLiteral("127.0.0.1");
    quint16 fileserverUdpPort = 9910;
    QString fileserverToken;
};

} // namespace syncplayer::servercore
