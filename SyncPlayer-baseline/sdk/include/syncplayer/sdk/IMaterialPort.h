#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::sdk {

struct MaterialSpec {
    std::string materialId;
    // 小写或大写 64 位十六进制 SHA-256。
    std::string sha256;
    // 0 表示未知；非 0 时同时校验大小。
    std::uint64_t sizeBytes = 0;
};

struct MaterialAcquireResult {
    std::uint64_t token = 0;
    MaterialSpec spec;
    bool ok = false;
    std::string localPath;
    std::string error;
};

class IMaterialPortListener {
public:
    virtual ~IMaterialPortListener() = default;

    // 异步获取完成（允许在 acquireAsync 内同步回调）。
    virtual void onMaterialAcquired(const MaterialAcquireResult& result) = 0;
};

// 协议下载实现的接收端：PlayerClient 把 MaterialData 转交到这里。
class IMaterialDataSink {
public:
    virtual ~IMaterialDataSink() = default;

    virtual void onMaterialData(const std::string& sha256,
                                std::uint64_t offset,
                                bool last,
                                const std::vector<std::uint8_t>& data) = 0;
    virtual void onMaterialDataError(const std::string& message) = 0;
};

class IMaterialLibrarySink {
public:
    virtual ~IMaterialLibrarySink() = default;

    virtual void onClientReady() = 0;
    virtual void onClientDisconnected() = 0;
    virtual void onMaterialList(const protocol::MaterialList& list) = 0;
    virtual void onMaterialListChanged(const protocol::MaterialListChanged& changed) = 0;
    virtual void onMaterialOperationResult(const protocol::MaterialOperationResult& result) = 0;
};

// 素材获取与整文件校验端口；实现负责临时文件、校验与原子发布。
class IMaterialPort {
public:
    virtual ~IMaterialPort() = default;

    virtual void setListener(IMaterialPortListener* listener) = 0;
    // 查询本地缓存（仅做存在/大小检查）；命中返回 true 并给出 localPath。
    virtual bool lookup(const MaterialSpec& spec, std::string& localPath) = 0;
    // 异步获取；完成后必须通过 listener 回调。
    virtual bool acquireAsync(std::uint64_t token, const MaterialSpec& spec) = 0;
    virtual void cancel(std::uint64_t token) = 0;
    // 网络下载实现返回自身；本地实现返回 nullptr。
    virtual IMaterialDataSink* dataSink() { return nullptr; }
    // 带服务器清单的实现返回同步事件接收端。
    virtual IMaterialLibrarySink* librarySink() { return nullptr; }
    // 素材内容异常：删除本地缓存，下一次 acquireAsync 会重新下载（默认空实现）。
    virtual void invalidate(const std::string& sha256) { (void)sha256; }
    // 主播本地文件覆盖：materialId → 绝对路径（默认空实现）。
    virtual void setSourcePath(const std::string& materialId, const std::string& path)
    {
        (void)materialId;
        (void)path;
    }
};

} // namespace syncplayer::sdk
