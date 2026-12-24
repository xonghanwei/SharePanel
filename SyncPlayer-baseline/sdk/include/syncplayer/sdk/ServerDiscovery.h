#pragma once

#include <QString>

#include <cstdint>

namespace syncplayer::sdk {

// UDP 广播发现到的服务端信息；host 取自应答包的源地址。
struct DiscoveredServer {
    QString host;
    std::uint16_t controlPort = 0;
    std::uint16_t backupPort = 0;
    std::uint16_t filePort = 0;
    std::uint16_t httpPort = 0;
    std::uint16_t lightingFilePort = 0;
    QString name;
};

// 向局域网广播发现请求并等待首个有效（标签/签名/nonce 均匹配）应答。
// role 取 "host" 或 "replica"，mac 为客户端稳定标识；timeoutMs 建议 500~1000ms。
bool discoverServer(std::uint16_t discoveryPort, int timeoutMs,
                    const QString& role, const QString& mac,
                    DiscoveredServer* result);

} // namespace syncplayer::sdk
