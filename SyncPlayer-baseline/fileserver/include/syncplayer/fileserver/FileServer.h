#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "syncplayer/fileserver/IManifestStore.h"
#include "syncplayer/material/MaterialStore.h"
#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::fileserver {

class FileServer final {
public:
    using SendFn = std::function<bool(protocol::RoomId,
                                      protocol::Role,
                                      protocol::Guid,
                                      const protocol::Message&)>;
    using BroadcastFn = std::function<void(const protocol::Message&)>;
    using InUseFn = std::function<bool(const std::string& materialHash)>;
    // 把回调切回拥有 FileServer 的事件线程；设置后才启用独立分发线程。
    using PostFn = std::function<void(std::function<void()>)>;
    // 灯光条目 id 的解析入口：以服务端灯光注册表为权威时可替换默认实现。
    using LightingIdResolver = std::function<std::string(const std::string& fileName)>;
    // 播放列表刷新准入：返回 false 时 reason 写入明确原因。
    using ListRefreshGuard = std::function<bool(std::string& reason)>;

    // 仅启用素材数据集（测试/精简部署）。
    FileServer(std::string rootDirectory, IManifestStore& manifestStore);
    // 启用素材与灯光两份独立数据集：灯光根目录为 <root>/lighting，对象库共用。
    FileServer(std::string rootDirectory,
               IManifestStore& manifestStore,
               IManifestStore& lightingManifestStore);
    ~FileServer();

    FileServer(const FileServer&) = delete;
    FileServer& operator=(const FileServer&) = delete;

    void setCallbacks(SendFn send, BroadcastFn broadcast, InUseFn inUse);
    void setListRefreshGuard(ListRefreshGuard guard);
    void setPost(PostFn post);
    // 默认解析为“文件名去掉最后一个扩展名”；改名/注册表变化时替换此入口即可。
    void setLightingIdResolver(LightingIdResolver resolver);
    bool start(std::string& error);
    bool rescan(std::string& error);
    // 删除素材（含原始文件、清单与对象库），使用中/上传中的素材会被拒绝。
    // 仅在事件线程调用。
    bool deleteMaterial(const std::string& sha256, std::string& error);
    // 按条目 id 删除一条目录条目（灯光库里 materialId=entryId）。
    // 关联关系由灯光注册表维护；这里只按 id 精确删除，避免按 SHA 误删同内容的其它条目。
    // 对象文件仅当两个数据集都不再引用该 SHA 时才回收（引用按需扫描，不落盘）。
    bool deleteEntry(const std::string& materialId, std::string& error);
    bool deleteLightingEntry(const std::string& entryId, std::string& error);

    // 在调用方完成素材复制后显式执行一次增量同步，不做目录轮询或常驻监听。
    // 新增文件自动入库、删除文件自动下架并广播；只在事件线程调用。
    bool syncFromFolder(std::string& error);
    // 灯光目录增量同步：同样按文件扫描入库并广播变化。
    bool syncLightingFromFolder(std::string& error);
    // 灯光目录全量重扫（启动/显式刷新时使用）。
    bool rescanLighting(std::string& error);

    // 素材导入拆成两步：importMaterialFile 可在工作线程执行（复制到 files/、
    // 计算哈希并写入对象库），commitMaterials 必须在事件线程执行（更新清单并广播）。
    bool importMaterialFile(const std::string& nativePath,
                            const std::string& materialId,
                            MaterialEntry& entry,
                            std::string& error);
    bool commitMaterials(std::vector<MaterialEntry> entries, std::string& error);

    // 返回 true 表示消息属于 FileServer 并已处理。
    bool handleMessage(protocol::RoomId roomId,
                       protocol::Role role,
                       protocol::Guid sessionId,
                       const protocol::Message& message);
    void onSessionClosed(protocol::RoomId roomId, protocol::Guid sessionId);

    // 素材数据集。
    const std::vector<MaterialEntry>& materials() const noexcept
    {
        return material_.manifest.materials;
    }
    std::uint64_t revision() const noexcept { return material_.manifest.libraryRevision; }
    // 灯光数据集。
    const std::vector<MaterialEntry>& lightingMaterials() const noexcept
    {
        return lighting_.manifest.materials;
    }
    std::uint64_t lightingRevision() const noexcept
    {
        return lighting_.manifest.libraryRevision;
    }
    const std::string& lastError() const noexcept { return lastError_; }
    // 仅在素材数据集里查找（播放/播放列表只认素材）。
    const MaterialEntry* find(const std::string& materialHash) const;
    // 在灯光数据集里查找。
    const MaterialEntry* findLighting(const std::string& materialHash) const;
    // 两个数据集都查（下载按内容哈希，对象库共用）。
    const MaterialEntry* findAny(const std::string& materialHash) const;
    material::MaterialStore& objects() noexcept { return objects_; }

private:
    struct Dataset {
        std::string rootDirectory;
        IManifestStore* store = nullptr;
        ManifestData manifest;
        // 上次成功同步时各文件名的修改时间。
        std::map<std::string, std::uint64_t> folderMtimes;
    };

    struct DownloadKey {
        protocol::RoomId roomId = 0;
        protocol::Guid sessionId{};

        bool operator<(const DownloadKey& other) const noexcept
        {
            return roomId < other.roomId ||
                (roomId == other.roomId && sessionId < other.sessionId);
        }
    };

    struct DownloadJob {
        protocol::RoomId roomId = 0;
        protocol::Role role = protocol::Role::Replica;
        protocol::Guid sessionId{};
        protocol::AuthBlock auth;
        std::string hash;
        std::uint64_t offset = 0;
        std::uint32_t maxBytes = 0;
    };

    // 上传按“房间 + 会话 + 内容哈希”索引：同一房间可多素材并发上传，
    // 且分播断线不会误取消主播正在进行的上传。
    struct UploadKey {
        protocol::RoomId roomId = 0;
        protocol::Guid sessionId{};
        std::string sha256;

        bool operator<(const UploadKey& other) const noexcept
        {
            if (roomId != other.roomId) {
                return roomId < other.roomId;
            }
            if (sessionId != other.sessionId) {
                return sessionId < other.sessionId;
            }
            return sha256 < other.sha256;
        }
    };

    bool publishManifest(Dataset& dataset, std::vector<MaterialEntry> entries,
                         std::string& error);
    bool rescanDataset(Dataset& dataset, bool lighting, std::string& error);
    bool syncDataset(Dataset& dataset, bool lighting, std::string& error);
    bool prepareMaterial(const std::string& nativePath,
                         const std::string& materialId,
                         MaterialEntry& entry,
                         std::string& error);
    std::string resolveLightingId(const std::string& fileName) const;
    const MaterialEntry* findIn(const Dataset& dataset, const std::string& hash) const;
    void notifyChanged();
    void enqueueDownload(DownloadJob job);
    void downloadWorkerLoop();
    void sendOperation(protocol::RoomId roomId,
                       protocol::Role role,
                       protocol::Guid sessionId,
                       protocol::MaterialOperation operation,
                       const std::string& hash,
                       bool success,
                       const std::string& message);
    void sendError(protocol::RoomId roomId,
                   protocol::Role role,
                   protocol::Guid sessionId,
                   protocol::ErrorCode code,
                   const std::string& message);
    bool removeObjectIfUnreferenced(const std::string& hash, std::string& error);
    bool downloadInUse(const std::string& hash) const;

    std::string rootDirectory_;
    // 素材数据集：<root>/files + 外部注入的清单。
    Dataset material_;
    // 灯光数据集：<root>/lighting/files；store 为空表示未启用。
    Dataset lighting_;
    material::MaterialStore objects_;
    LightingIdResolver lightingIdResolver_;
    ListRefreshGuard listRefreshGuard_;
    SendFn send_;
    BroadcastFn broadcast_;
    InUseFn inUse_;
    // 同一房间可多素材并发上传，待发布素材名按 (房间, 内容哈希) 记录。
    std::map<UploadKey, std::string> pendingUploadIds_;
    std::map<DownloadKey, std::set<std::string>> activeDownloads_;
    std::string lastError_;

    PostFn post_;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::thread downloadThread_;
    std::mutex downloadMutex_;
    std::condition_variable downloadCv_;
    std::deque<DownloadJob> downloadJobs_;
    bool downloadStop_ = false;
};

} // namespace syncplayer::fileserver
