#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace syncplayer::protocol {

// 服务发现使用独立的 UDP 端口，与 TCP 控制/文件通道无关。
inline constexpr std::uint16_t kDiscoveryPort = 49100;
// 房间状态广播与发现请求/应答共用固定端口 49100，不另开状态端口。
// 依据：docs/architecture/server-discovery.md §9、§10。
inline constexpr std::uint32_t kDiscoveryVersion = 1;

// 报文识别标签：必须是该值且 version 匹配才按发现报文处理，避免误识别其他 UDP 数据。
inline constexpr std::string_view kDiscoveryTag = "SYNCPLAYER_DISCOVERY_V1";

// 三端统一的预共享密钥；可用环境变量 SP_DISCOVERY_KEY 覆盖（服务端与客户端必须一致）。
inline constexpr std::string_view kDiscoverySharedKey = "SyncPlayer-Discovery-2026";

// 客户端广播查询内容。
struct DiscoveryRequest {
    std::string role; // "host" / "replica"
    std::string mac;
    std::string name;
    std::string nonce; // 由编解码层生成/校验
};

// 服务端应答内容：客户端用 UDP 包源地址作为服务器 IP。
struct DiscoveryReply {
    std::string serverId;
    std::string name;
    std::uint16_t controlPort = 0;      // 主监听端口
    std::uint16_t backupPort = 0;       // 备用监听端口（主端口 +1）
    std::uint16_t filePort = 0;         // 素材文件服务端口
    std::uint16_t httpPort = 0;         // HTTP 管理接口端口，0=未启用
    std::uint16_t lightingFilePort = 0; // 灯光文件服务端口
    std::string nonce;                  // 回显请求 nonce
};

// 单个分播的公开状态。
struct DiscoveryReplicaState {
    std::string name;
    bool online = false;
    std::string state; // 房间阶段名，例如 playing / idle
};

// 单个房间的公开状态。
struct DiscoveryRoomState {
    std::uint32_t roomId = 0;
    bool hostPresent = false;
    bool hostOnline = false;
    std::string hostName;
    std::string hostState;
    std::uint16_t replicaCount = 0;
    std::uint16_t replicaOnlineCount = 0;
    std::vector<DiscoveryReplicaState> replicas;
};

// 服务端定期广播的房间状态快照（type=state）。
struct DiscoveryState {
    std::string serverId;
    std::string name;
    std::uint16_t controlPort = 0;
    std::uint16_t backupPort = 0;
    std::uint16_t filePort = 0;
    std::uint16_t httpPort = 0;
    std::uint16_t lightingFilePort = 0;
    std::uint16_t maxRooms = 4;
    std::uint16_t maxHostsPerRoom = 1;
    std::uint16_t maxReplicasPerRoom = 5;
    std::vector<DiscoveryRoomState> rooms;
    std::string nonce;
};

} // namespace syncplayer::protocol
