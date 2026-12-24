#pragma once

#include <cstdint>
#include <string>

namespace syncplayer::sdk {

struct LightingSpec {
    // 稳定标识，决定下载路径与日志。
    std::string lightingId;
    // 64 位十六进制 SHA-256，校验与本地缓存键。
    std::string lightingHash;
    // 0 表示未知；非 0 时同时校验大小。
    std::uint64_t sizeBytes = 0;
};

// 灯光文件获取与整文件校验端口；实现负责临时文件、校验与原子发布。
class ILightingPort {
public:
    virtual ~ILightingPort() = default;

    // 成功时 localPath 指向已完成 SHA-256 校验的 .artrec。
    virtual bool acquire(const LightingSpec& spec, std::string& localPath) = 0;
};

} // namespace syncplayer::sdk
