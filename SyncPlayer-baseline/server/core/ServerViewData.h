#pragma once

#include <QString>

#include <cstdint>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::servercore {

// 命令回执：UI 只负责把 detail 展示出来，不参与业务判定。
struct CommandResult {
    bool ok = false;
    QString detail;
};

// ---- 只读视图：UI 渲染所需的全部业务数据，由服务器对象一次性给出 ----

struct MaterialView {
    QString materialId;
    qulonglong sizeBytes = 0;
    QString sha256;
    bool inUse = false;
};

struct RoomView {
    protocol::RoomId roomId = 0;
    protocol::Phase phase = protocol::Phase::Idle;
    std::uint64_t epoch = 0;
    std::uint64_t playbackId = 0;
    // v5.6：显式成员列表取代 8 位就绪/期望掩码。
    std::vector<protocol::RoomMemberInfo> members;
    std::uint8_t syncStrictness = 1;
    bool hasMaterial = false;
    QString materialId;
    QString materialHash;
    // -1 表示该素材不在素材库（仍显示 materialId）。
    qint64 materialSizeBytes = -1;
    protocol::PositionUs positionUs = 0;
    // 0=顺序 1=列表循环 2=单曲循环。
    std::uint8_t playlistLoop = 1;
    bool stale = false;
    bool playing = false;
};

struct SessionView {
    protocol::RoomId roomId = 0;
    protocol::Role role = protocol::Role::Replica;
    protocol::Guid sessionId{};
    std::uint64_t generation = 0;
    QString name;
    QString mac;
    std::string configJson;
    bool online = false;
    bool volumeSupported = false;
    bool volumeKnown = false;
    int volume = 100;
    bool muted = false;
    int protocolMinor = 0;
};

// 会话计数：只暴露 UI 需要的两个值，避免视图头文件依赖会话层实现。
struct SessionCounts {
    std::uint64_t joins = 0;
    std::uint64_t joinRejected = 0;
};

struct ServerViewData {
    // 监听状态
    bool listening = false;
    QString bindAddress;
    quint16 controlPort = 0;
    quint16 backupPort = 0;
    quint16 filePort = 0;
    quint16 adminPort = 0;
    quint16 maxRooms = 0;
    quint16 maxHostsPerRoom = 0;
    quint16 maxReplicasPerRoom = 0;

    // 素材库
    QString materialDir;
    std::uint64_t materialRevision = 0;
    std::vector<MaterialView> materials;

    // 房间与会话
    std::vector<protocol::RoomId> roomIds;
    std::vector<RoomView> rooms;
    std::vector<SessionView> sessions;

    // 计数
    std::size_t connectionCount = 0;
    SessionCounts sessionCounts;
};

} // namespace syncplayer::servercore
