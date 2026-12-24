#pragma once

#include <QFileSystemWatcher>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "syncplayer/fileserver/FileTypes.h"
#include "syncplayer/http/HttpServer.h"
#include "syncplayer/lighting/LightingBindingStore.h"
#include "syncplayer/observability/ExceptionLog.h"
#include "syncplayer/observability/JsonLogger.h"
#include "syncplayer/observability/MetricsRegistry.h"
#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/servercatalog/ServerRoomCatalog.h"
#include "syncplayer/servercatalog/ServerRoomTransport.h"
#include "syncplayer/session/SessionExceptionQueue.h"
#include "syncplayer/session/ServerSessionService.h"
#include "syncplayer/storage/MemoryRoomStateStore.h"
#include "syncplayer/transport/QtDiscoveryResponder.h"
#include "syncplayer/transport/ServerQtTcpServer.h"

#include "LocalMaterialLibrary.h"
#include "ServerConfig.h"
#include "ServerFeatureGates.h"
#include "ServerUi.h"

namespace syncplayer::model {
struct SyncState;
}

namespace syncplayer::servercore {

// 服务器层面的核心对象：创建并持有会话层、房间目录/管家、调度器、异常队列、
// 文件/发现/HTTP 等业务对象，负责装配、生命周期与全部业务命令。
// 对 UI 只暴露“只读视图 + 命令”（IServerUiHost），不暴露业务对象。
class ServerCore final : public QObject, public serverui::IServerUiHost {
    Q_OBJECT

public:
    explicit ServerCore(ServerConfig config, QObject* parent = nullptr);
    ~ServerCore() override;

    ServerCore(const ServerCore&) = delete;
    ServerCore& operator=(const ServerCore&) = delete;

    // 装配 + 启动（监听、文件通道、发现、HTTP、素材库）。
    void start();
    // 按配置创建并显示唯一一种 UI 实现（UI 与业务对象并列，由本对象持有）。
    void startUi();
    // 关服：按既定顺序停装配、排空队列、join 线程。
    void stop();

    const ServerConfig& config() const noexcept { return config_; }

    // ---- IServerUiHost：只读视图 ----
    // 每次调用都重新汇总；同时负责业务状态观察日志（阶段/连接/会话/素材）。
    ServerViewData view(protocol::RoomId observedRoom = 0) override;
    // 轻量素材快照：不产生日志、不触发下发。
    std::vector<MaterialView> materialSnapshot() override;
    // 状态聚合根：Web/UI 与 HTTP 共用同一份全量结构。
    model::SyncState syncState() override;

    // ---- IServerUiHost：命令 ----
    CommandResult relisten(const QString& bindAddress, quint16 port) override;
    CommandResult setRoomMode(protocol::RoomId roomId, std::uint8_t mode) override;
    CommandResult manualStart(protocol::RoomId roomId) override;
    bool kickSession(protocol::RoomId roomId, protocol::Role role,
                     protocol::Guid sessionId) override;
    void setPortVolume(protocol::RoomId roomId, protocol::Role role,
                       protocol::Guid sessionId, int volume, bool muted) override;
    void rescanMaterials() override;
    CommandResult deleteMaterial(const QString& sha256) override;
    void startMaterialImport(const QStringList& inputs) override;
    void addUsbMaterials() override;
    // 灯光库明细：界面从灯光控制器汇总后交给核心缓存并安排下发。
    void setLightingLibrary(protocol::LightingLibrary message) override;

private:
    // 通知独立 sp_fileserver 重扫素材库（UDP update）。
    void requestFileserverUpdate();
    // 监听服务端素材/灯光源目录，文件增删后自动补发 update。
    void watchSourceDirectories();
    const std::vector<fileserver::MaterialEntry>& fileMaterials() const;
    const std::vector<fileserver::MaterialEntry>& fileLightingMaterials() const;
    std::uint64_t fileRevision() const;
    std::uint64_t fileLightingRevision() const;
    const fileserver::MaterialEntry* fileFind(const std::string& materialHash) const;
    const fileserver::MaterialEntry* fileFindAny(const std::string& materialHash) const;
    bool rescanFiles(std::string& error);
    bool rescanLightingFiles(std::string& error);
    bool deleteFileMaterial(const std::string& sha256, std::string& error);
    bool deleteFileEntry(const std::string& materialId, std::string& error);
    bool deleteLightingFileEntry(const std::string& entryId, std::string& error);
    bool syncFilesFromFolder(std::string& error);
    bool syncLightingFilesFromFolder(std::string& error);
    bool importFileMaterial(const std::string& nativePath, const std::string& materialId,
                            fileserver::MaterialEntry& entry, std::string& error);
    bool commitFileMaterials(std::vector<fileserver::MaterialEntry> entries,
                             std::string& error);

    // 主播点选：文件通道的 MaterialSelect 转成房间准备（Prepare）并下发。
    // 以播放列表索引为主；索引缺省时才回退 materialHash 匹配。
    void handleMaterialSelect(protocol::RoomId roomId, protocol::Role role,
                              protocol::Guid sessionId, const std::string& materialHash,
                              std::uint32_t playlistIndex);
    bool startListening();
    void startBackupListener();
    // 新栈 Catalog 装配：只创建新栈对象，不触碰旧房间目录/管家。
    void startServerCatalogV2();
    void stopServerCatalogV2();
    // HTTP 归属：非 Web 模式挂旧管理路由；Web 模式只承载 Web UI，不挂管理路由。
    void startHttpListener();
    void startAdminListener();
    void startWebUiHttpListener();
    bool importMaterial(const QString& path);
    // 旧 applyRoomSpec 声明已随旧房间装配移除（2026-11-29）。
    // const std::function<void(protocol::RoomId)>& applyOne,
    // const std::function<void()>& applyAll);
    void logStatus(const QString& text);
    QString listenerText() const;
    protocol::DiscoveryState buildDiscoveryState();
    // 只向支持灯光库且尚未收到当前版本的在线会话下发。
    void flushLightingLibrary(const std::vector<SessionView>& sessions);
    // 状态聚合：HTTP v1 只读接口使用；每次请求生成一份全量快照。
    model::SyncState makeSyncState();
    http::HttpResponse handleStateRequest(const http::HttpRequest& request);

    ServerConfig config_;
    ServerFeatureGates gates_;
    std::vector<protocol::RoomId> roomIds_;

    // 新栈独占存储：与旧路径的 store_ 完全隔离，避免任何双写。
    storage::MemoryRoomStateStore catalogStoreV2_;
    // 只读素材库视图：读独立 sp_fileserver 写出的 catalog.json。
    LocalMaterialLibrary materialLibrary_;
    // (lighting catalog 由 LocalMaterialLibrary 统一读取)
    
    
    lighting::LightingBindingStore lightingBindings_;
    // 新栈 Catalog：构造顺序在 service_ 之前，供会话层作为唯一 host 适配器。
    std::unique_ptr<servercatalog::ServerRoomCatalog> serverCatalogV2_;
    // 新栈下行出口适配器（包装 ServerSessionService）与会话层异常队列。
    std::unique_ptr<servercatalog::IServerRoomTransport> roomTransportV2_;
    std::unique_ptr<session::SessionExceptionQueue> sessionExceptionQueueV2_;
    std::unique_ptr<observability::IExceptionLogSink> exceptionLogSinkV2_;
    session::ServerSessionService service_;
    transport::ServerQtTcpServer server_;
    transport::QtDiscoveryResponder discoveryResponder_;
    quint32 fileserverUpdateId_ = 0;
    // 服务端素材/灯光源目录监听：增删文件后通过 UDP update 通知 fileserver。
    QFileSystemWatcher sourceWatcher_;
    QTimer* fileserverUpdateTimer_ = nullptr;

    observability::MetricsRegistry metrics_;
    observability::JsonLogger jsonLogger_;
    std::unique_ptr<http::HttpServer> httpServer_;
    // UI 对象：只做显示与发命令，和会话层/房间目录/管家并列挂在服务器对象下。
    // 具体实现由 ServerConfig::uiKind 决定，同一时刻只有一种生效。
    std::unique_ptr<serverui::IServerUi> ui_;

    bool started_ = false;
    bool stopped_ = false;
    bool listening_ = false;
    quint16 controlPort_ = 0;
    quint16 filePort_ = 0;
    quint16 adminPort_ = 0;
    // Web UI HTTP 承载端口/绑定地址；与旧管理路由互斥，只启用其中一个。
    quint16 uiHttpPort_ = 0;
    QString uiHttpBindAddress_;
    // 实际生效的 HTTP 端口（管理路由或 Web UI），用于发现报文与只读视图。
    quint16 httpPort_ = 0;
    QString bindAddress_;

    // 业务状态观察缓存（只用于日志与下发去重）。
    int lastConnectionCount_ = -1;
    int lastPhase_ = -1;
    std::uint64_t lastRevision_ = 0;
    QStringList knownSessions_;
    std::map<protocol::RoomId, qint64> preparingSinceMs_;
    std::map<protocol::RoomId, qint64> preparingWarnAtMs_;

    // 素材导入：复制在独立线程，完成后回到界面线程同步入库。
    std::thread materialImportThread_;
    bool materialImportRunning_ = false;

    // 灯光库明细缓存。
    protocol::LightingLibrary lightingLibraryMessage_;
    bool lightingLibrarySet_ = false;
    QSet<QString> lightingLibrarySent_;
    // HTTP v1 状态快照版本：每次成功生成递增，保证根 revision 单调。
    std::uint64_t syncStateRevision_ = 0;
};

} // namespace syncplayer::servercore
