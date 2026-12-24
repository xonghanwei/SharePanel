#include "ServerCore.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QStorageInfo>
#include <QTcpServer>
#include <QUdpSocket>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

#include "syncplayer/lighting/LightingAssetStore.h"
#include "syncplayer/log/Log.h"
#include "syncplayer/protocol/Discovery.h"
#include "syncplayer/sdk/Sha256.h"

#include "SyncStateMapper.h"

namespace syncplayer::servercore {
namespace {

using servercatalog::TeardownReason;

protocol::MonoUs steadyNow()
{
    return static_cast<protocol::MonoUs>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

const char* phaseName(protocol::Phase phase)
{
    switch (phase) {
    case protocol::Phase::Idle:
        return "空闲";
    case protocol::Phase::Loaded:
        return "已加载";
    case protocol::Phase::Playing:
        return "播放中";
    case protocol::Phase::Paused:
        return "暂停";
    case protocol::Phase::Preparing:
        return "准备中";
    case protocol::Phase::Scheduled:
        return "待起播";
    case protocol::Phase::Stopping:
        return "收尾中";
    }
    return "未知";
}

const char* phaseKey(protocol::Phase phase)
{
    switch (phase) {
    case protocol::Phase::Idle:
        return "idle";
    case protocol::Phase::Loaded:
        return "loaded";
    case protocol::Phase::Playing:
        return "playing";
    case protocol::Phase::Paused:
        return "paused";
    case protocol::Phase::Preparing:
        return "preparing";
    case protocol::Phase::Scheduled:
        return "scheduled";
    case protocol::Phase::Stopping:
        return "stopping";
    }
    return "unknown";
}

QString utf8(const std::string& value)
{
    return QString::fromUtf8(value.data(), static_cast<int>(value.size()));
}

std::string nativePath(const QString& path)
{
    return QFile::encodeName(path).toStdString();
}

std::string lowerHash(std::string hash)
{
    for (char& character : hash) {
        if (character >= 'A' && character <= 'F') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return hash;
}

bool isMediaFile(const QString& path)
{
    static const QStringList extensions{
        QStringLiteral("mp4"), QStringLiteral("mkv"), QStringLiteral("mov"),
        QStringLiteral("avi"), QStringLiteral("mp3"), QStringLiteral("wav"),
        QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
        QStringLiteral("m4v"), QStringLiteral("flac"), QStringLiteral("aac"),
    };
    return extensions.contains(QFileInfo(path).suffix().toLower());
}

// U 盘识别：Windows 下只认 DRIVE_REMOVABLE，避免误扫本机数据盘。
bool isRemovableVolume(const QStorageInfo& storage)
{
#if defined(_WIN32)
    const QString root = QDir::toNativeSeparators(storage.rootPath());
    return GetDriveTypeW(reinterpret_cast<LPCWSTR>(root.utf16())) == DRIVE_REMOVABLE;
#else
    (void)storage;
    return false;
#endif
}

QStringList collectFolderMedia(const QString& directory)
{
    QStringList files;
    QDirIterator iterator(directory, QDir::Files | QDir::NoSymLinks,
                          QDirIterator::Subdirectories);
    while (iterator.hasNext()) {
        const QString path = iterator.next();
        if (isMediaFile(path)) {
            files.push_back(path);
        }
    }
    return files;
}

bool isTcpPortFree(const QHostAddress& address, quint16 port)
{
    QTcpServer probe;
    const bool ok = probe.listen(address, port);
    probe.close();
    return ok;
}

quint16 findFreeTcpPort(const QHostAddress& address, quint16 start)
{
    for (int offset = 0; offset < 200; ++offset) {
        const int candidate = static_cast<int>(start) + offset;
        if (candidate > 65535) {
            break;
        }
        const auto port = static_cast<quint16>(candidate);
        if (isTcpPortFree(address, port)) {
            return port;
        }
    }
    return 0;
}

// 状态聚合开关：默认开启；SYNC_PLAYER_STATE_JSON=0/false/off/no 时恢复旧路径。
bool syncStateJsonEnabled()
{
    static const bool enabled = [] {
        const char* value = std::getenv("SYNC_PLAYER_STATE_JSON");
        if (value == nullptr || *value == '\0') {
            return true;
        }
        std::string text(value);
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return !(text == "0" || text == "false" || text == "off" || text == "no");
    }();
    return enabled;
}

// 从 /api/v1/rooms/{roomId} 这类路径取房间号；非纯数字或带子路径均失败。
bool parseRoomId(const std::string& path, const std::string& prefix,
                 protocol::RoomId& roomId)
{
    if (path.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }
    const std::string digits = path.substr(prefix.size());
    if (digits.empty() || digits.find('/') != std::string::npos) {
        return false;
    }
    try {
        std::size_t consumed = 0;
        const unsigned long long value = std::stoull(digits, &consumed);
        if (consumed != digits.size()) {
            return false;
        }
        roomId = static_cast<protocol::RoomId>(value);
        return true;
    } catch (...) {
        return false;
    }
}

session::ServerSessionServiceConfig makeSessionConfig(
    const std::vector<protocol::RoomId>& roomIds,
    std::size_t maxReplicas,
    std::size_t maxMembersPerRoom,
    std::size_t maxRooms,
    bool allowRuntimeRoomCreation,
    int followLoadRetryIntervalSec)
{
    session::ServerSessionServiceConfig config;
    // 3 秒一轮、每轮 3 秒响应窗口；主播与分播同阈值，连续 9 轮（约 27 秒）无回复判死机。
    config.heartbeat.roundIntervalUs = 3'000'000;
    config.heartbeat.responseWindowUs = 3'000'000;
    config.heartbeat.maxMissedRounds = 9;
    config.maxReplicas = maxReplicas;
    config.maxMembersPerRoom = maxMembersPerRoom;
    config.maxRooms = maxRooms;
    // 配置硬上限：房间数 ≤ 4，所有房间容量合计 ≤ 30；超限由会话层拒绝启动。
    config.maxTotalMembers = 30;
    config.allowedRoomIds.clear();
    for (const protocol::RoomId roomId : roomIds) {
        config.allowedRoomIds.insert(roomId);
    }
    if (config.allowedRoomIds.empty()) {
        config.allowedRoomIds.insert(1);
    }
    if (!roomIds.empty()) {
        // roomId=0 的自动进房仍以主房间为候选：分播要跟主播同房，不能自动散到空房间。
        config.autoRoomIds = {roomIds.front()};
    }
    config.allowRuntimeRoomCreation = allowRuntimeRoomCreation;
    config.followLoadRetryIntervalUs = followLoadRetryIntervalSec <= 0
        ? 0
        : static_cast<protocol::MonoUs>(followLoadRetryIntervalSec) * 1'000'000;
    return config;
}

servercatalog::ServerRoomCatalog::Config makeCatalogConfig(int strictness,
                                                          int followStartLeadMs,
                                                          std::size_t maxMembersPerRoom,
                                                          int followJoinWindowSec,
                                                          int followLoadAckTimeoutSec,
                                                          int followPlayingAckTimeoutSec,
                                                          int followInterRoundWindowSec)
{
    servercatalog::ServerRoomCatalog::Config config;
    config.maxMembersPerRoom = maxMembersPerRoom == 0 ? 6 : maxMembersPerRoom;
    config.followJoinWindowUs = followJoinWindowSec <= 0
        ? 0
        : static_cast<protocol::MonoUs>(followJoinWindowSec) * 1'000'000;
    config.followLoadAckTimeoutUs = followLoadAckTimeoutSec <= 0
        ? 0
        : static_cast<protocol::MonoUs>(followLoadAckTimeoutSec) * 1'000'000;
    config.followPlayingAckTimeoutUs = followPlayingAckTimeoutSec <= 0
        ? 0
        : static_cast<protocol::MonoUs>(followPlayingAckTimeoutSec) * 1'000'000;
    config.followInterRoundWindowUs = followInterRoundWindowSec <= 0
        ? 0
        : static_cast<protocol::MonoUs>(followInterRoundWindowSec) * 1'000'000;
    config.syncStrictness = strictness >= 0 && strictness <= 255
        ? static_cast<std::uint8_t>(strictness)
        : 1;
    if (followStartLeadMs > 0) {
        config.followStartLeadUs = static_cast<protocol::MonoUs>(followStartLeadMs) * 1000;
    }
    return config;
}

// 新栈唯一下行出口：只调用会话层公开方法，不持有连接。
class SessionRoomTransport final : public servercatalog::IServerRoomTransport {
public:
    explicit SessionRoomTransport(session::ServerSessionService& service)
        : service_(service)
    {
    }

    bool send(protocol::RoomId roomId,
              protocol::Role role,
              protocol::Guid sessionId,
              const protocol::Message& message) override
    {
        return service_.sendToSession(roomId, role, sessionId, message);
    }

    std::size_t broadcast(protocol::RoomId roomId,
                          const protocol::Message& message,
                          bool includeHost) override
    {
        return service_.broadcastToRoom(roomId, message, includeHost);
    }

    std::size_t broadcastTimecode(protocol::RoomId roomId,
                                  const protocol::Timecode& timecode) override
    {
        return service_.broadcastTimecode(roomId, timecode);
    }

    bool sendSnapshot(protocol::RoomId roomId,
                      protocol::Role role,
                      protocol::Guid sessionId,
                      const protocol::RoomSnapshot& snapshot,
                      bool supersedePending) override
    {
        return service_.sendSnapshotToSession(roomId, role, sessionId, snapshot,
                                              supersedePending);
    }

    bool closeSession(protocol::RoomId roomId,
                      protocol::Role role,
                      protocol::Guid sessionId,
                      TeardownReason reason,
                      bool notifyKicked) override
    {
        (void)reason;
        (void)notifyKicked;
        // 新会话层只暴露统一踢出入口：下发 SessionKicked 并收回连接。
        return service_.kickSession(roomId, role, sessionId);
    }

    protocol::MonoUs nowMonoUs() const override { return steadyNow(); }

private:
    session::ServerSessionService& service_;
};

class StderrExceptionLogSink final : public observability::IExceptionLogSink {
public:
    void onException(const observability::ExceptionRecord& record) noexcept override
    {
        std::fprintf(stderr,
                     "[ServerCore] exception layer=%u type=%u room=%u session=%s "
                     "conn=%llu job=%llu status=%u\n",
                     static_cast<unsigned>(record.layer),
                     static_cast<unsigned>(record.type),
                     static_cast<unsigned>(record.roomId),
                     protocol::guidToHex(record.sessionId).c_str(),
                     static_cast<unsigned long long>(record.connectionId),
                     static_cast<unsigned long long>(record.jobId),
                     static_cast<unsigned>(record.statusCode));
    }
};

} // namespace

ServerCore::ServerCore(ServerConfig config, QObject* parent)
    : QObject(parent)
    , config_(std::move(config))
    , gates_(ServerFeatureGates::fromEnvironment())
    , materialLibrary_(QDir::cleanPath(config_.materialDir))
    , lightingBindings_(nativePath(
          QDir(config_.materialDir).filePath(QStringLiteral("lighting/bindings.json"))))
    , serverCatalogV2_(std::make_unique<servercatalog::ServerRoomCatalog>(
          catalogStoreV2_, makeCatalogConfig(gates_.syncStrictness, gates_.followStartLeadMs,
                                             config_.maxMembersPerRoom,
                                             config_.followJoinWindowSec,
                                             config_.followLoadAckTimeoutSec,
                                             config_.followPlayingAckTimeoutSec,
                                             config_.followInterRoundWindowSec)))
    , service_(*serverCatalogV2_,
               makeSessionConfig(config_.roomIds, config_.maxReplicasPerRoom,
                                 config_.maxMembersPerRoom,
                                 config_.maxRooms, gates_.runtimeRoomCreation,
                                 config_.followLoadAckTimeoutSec))
    , server_(service_)
{
    bindAddress_ = config_.bindAddress.trimmed();
    controlPort_ = config_.port;
    filePort_ = config_.filePort;
    adminPort_ = config_.adminPort;
    uiHttpPort_ = config_.uiHttpPort;
    uiHttpBindAddress_ = config_.uiHttpBindAddress.isEmpty()
        ? QStringLiteral("127.0.0.1")
        : config_.uiHttpBindAddress;
    config_.materialDir = QDir::cleanPath(config_.materialDir);
    roomIds_ = config_.roomIds;
    if (roomIds_.empty()) {
        roomIds_.push_back(1);
    }
    config_.roomIds = roomIds_;

    // 新栈下行出口与会话层异常队列在此装配；Catalog 只经接口访问。
    roomTransportV2_ = std::make_unique<SessionRoomTransport>(service_);
    exceptionLogSinkV2_ = std::make_unique<StderrExceptionLogSink>();
    sessionExceptionQueueV2_ = std::make_unique<session::SessionExceptionQueue>(
        [](const session::SessionJobException& event) {
            std::fprintf(stderr,
                         "[ServerCore] session job exception kind=%u room=%u "
                         "session=%s conn=%llu\n",
                         static_cast<unsigned>(event.kind),
                         static_cast<unsigned>(event.roomId),
                         protocol::guidToHex(event.sessionId).c_str(),
                         static_cast<unsigned long long>(event.connectionId));
        },
        steadyNow);
    sessionExceptionQueueV2_->setLogSink(exceptionLogSinkV2_.get());
    serverCatalogV2_->setTransport(roomTransportV2_.get());
    serverCatalogV2_->setExceptionLogSink(exceptionLogSinkV2_.get());

    // 源目录监听：服务端增删素材/灯光文件后，统一通过 UDP update 让 fileserver 重扫。
    fileserverUpdateTimer_ = new QTimer(this);
    fileserverUpdateTimer_->setSingleShot(true);
    fileserverUpdateTimer_->setInterval(400);
    connect(fileserverUpdateTimer_, &QTimer::timeout, this,
            [this] { requestFileserverUpdate(); });
    connect(&sourceWatcher_, &QFileSystemWatcher::directoryChanged, this,
            [this](const QString&) {
                // 目录被重建会丢失监听，先重新挂载。
                watchSourceDirectories();
                // 服务端批量导入期间由导入完成回调统一发 update，避免扫到半截文件。
                if (materialImportRunning_ || fileserverUpdateTimer_ == nullptr) {
                    return;
                }
                fileserverUpdateTimer_->start();
            });
}

ServerCore::~ServerCore()
{
    stop();
}

void ServerCore::start()
{
    if (started_) {
        return;
    }
    started_ = true;

    // 启动时装载素材↔灯光绑定表：Prepare 依据它把 .artrec 下发给播放端。
    // 帧率校验直接读灯光库文件，无需 UI 侧先加载灯光注册表。
    {
        const QString lightingFilesDir =
            QDir(config_.materialDir).filePath(QStringLiteral("lighting/files"));
        lightingBindings_.attachFrameRates(
            [lightingFilesDir](const std::string& lightingId,
                               std::uint16_t& frameRateX100) {
                const QString path = QDir(lightingFilesDir).filePath(
                    QString::fromStdString(lightingId) + QStringLiteral(".artrec"));
                std::string detail;
                return lighting::readArtRecFrameRateX100(nativePath(path),
                                                         frameRateX100, detail);
            });
        std::string bindingError;
        std::vector<std::string> rejected;
        if (!lightingBindings_.load(&bindingError, &rejected)) {
            logStatus(QStringLiteral("灯光绑定加载失败：%1").arg(utf8(bindingError)));
        } else if (!rejected.empty()) {
            logStatus(QStringLiteral("灯光绑定帧率不一致：%1 条").arg(rejected.size()));
        }
    }

    startServerCatalogV2();

    QString libraryError;
    if (!materialLibrary_.load(&libraryError) && !libraryError.isEmpty()) {
        logStatus(QStringLiteral("素材清单加载失败：%1").arg(libraryError));
    } else {
        logStatus(QStringLiteral("素材清单已加载：素材 %1，灯光 %2")
                      .arg(static_cast<int>(materialLibrary_.materials().size()))
                      .arg(static_cast<int>(materialLibrary_.lightingMaterials().size())));
    }
    connect(&materialLibrary_, &LocalMaterialLibrary::libraryChanged, this, [this] {
        if (serverCatalogV2_ != nullptr) {
            const std::size_t reloaded = serverCatalogV2_->reloadRooms();
            logStatus(QStringLiteral("素材清单变化，全房重载：%1 个房间")
                          .arg(static_cast<int>(reloaded)));
        }
    });
    watchSourceDirectories();

    if (!startListening()) {
        logStatus(QStringLiteral("控制端口监听失败"));
    }
    startHttpListener();
    startBackupListener();

    QString discoveryError;
    if (!discoveryResponder_.start(protocol::kDiscoveryPort, &discoveryError)) {
        logStatus(QStringLiteral("发现服务启动失败：%1").arg(discoveryError));
    } else {
        discoveryResponder_.setServerName(config_.nodeId);
        discoveryResponder_.setPorts(controlPort_, server_.secondaryPort(),
                                     filePort_, httpPort_, filePort_);
        discoveryResponder_.setStateProvider(
            [this] { return buildDiscoveryState(); });
        discoveryResponder_.setBroadcastInterval(config_.discoveryBroadcastIntervalMs);
    }

    jsonLogger_.start();
}

void ServerCore::startUi()
{
    if (ui_ != nullptr) {
        return;
    }
    ui_ = serverui::createServerUi(config_.uiKind, *this);
    if (ui_ != nullptr) {
        ui_->show();
    }
}

void ServerCore::stop()
{
    if (stopped_) {
        return;
    }
    stopped_ = true;

    // UI 与业务对象并列挂在服务器对象下：先释放 UI，再按顺序拆业务。
    if (ui_ != nullptr) {
        ui_->stop();
        ui_.reset();
    }

    stopServerCatalogV2();

    if (httpServer_ != nullptr) {
        httpServer_->close();
        httpServer_.reset();
    }
    discoveryResponder_.stop();
    jsonLogger_.stop();

    if (materialImportThread_.joinable()) {
        materialImportThread_.join();
    }

    server_.close();
    service_.stopAll();
}

void ServerCore::startServerCatalogV2()
{
    sessionExceptionQueueV2_->start();
    serverCatalogV2_->setSessionValidator(
        [this](const servercatalog::JobContext& context) {
            return service_.isSessionBindingCurrent(context.connectionId,
                                                    context.generation);
        });
    serverCatalogV2_->setDeliveryPost([this](std::function<void()> task) {
        QMetaObject::invokeMethod(this, std::move(task), Qt::QueuedConnection);
    });
    serverCatalogV2_->setSessionExceptionSink(
        [this](const servercatalog::JobException& event) {
            session::SessionJobException converted;
            converted.jobId = event.jobId;
            converted.connectionId = event.connectionId;
            converted.roomId = event.roomId;
            converted.sessionId = event.sessionId;
            converted.status = static_cast<std::uint8_t>(event.status);
            converted.atMonoUs = event.atMonoUs;
            converted.jobKind = static_cast<std::uint8_t>(event.kind);
            switch (event.reason) {
            case servercatalog::JobExceptionReason::RetryExhausted:
                converted.kind = session::SessionExceptionKind::RetryExhausted;
                break;
            case servercatalog::JobExceptionReason::DequeuedStale:
                converted.kind = session::SessionExceptionKind::DequeuedStale;
                break;
            case servercatalog::JobExceptionReason::ExecutionThrew:
            case servercatalog::JobExceptionReason::DestroyTimedOut:
                converted.kind = session::SessionExceptionKind::ExecutionThrew;
                break;
            }
            sessionExceptionQueueV2_->post(converted);
        });

    serverCatalogV2_->setSessionSender(
        [this](protocol::RoomId roomId, protocol::Role role,
               protocol::Guid sessionId, const protocol::Message& message) {
            return service_.sendToSession(roomId, role, sessionId, message);
        });
    serverCatalogV2_->setDiagnosticSink([](const std::string& line) {
        SP_LOG_INFO(QStringLiteral("Room"), QString::fromStdString(line));
    });
    // 进房下发当前素材：主播绑定且房间空闲、尚未确定当前素材时，按自动首项取列表首项。
    serverCatalogV2_->setAutoPrepareHook([this](protocol::RoomId roomId) {
        const auto& items = fileMaterials();
        if (items.empty()) {
            return;
        }
        handleMaterialSelect(roomId, protocol::Role::Host, protocol::kNullGuid,
                             items.front().sha256, 0);
    });
    // 会话层素材点选：播放器不再走文件通道，改由会话消息触发同一套 Prepare 编排。
    serverCatalogV2_->setMaterialSelectHook(
        [this](protocol::RoomId roomId, protocol::Role role, protocol::Guid sessionId,
               const std::string& materialHash, std::uint32_t playlistIndex) {
            handleMaterialSelect(roomId, role, sessionId, materialHash, playlistIndex);
        });
    // 连播：服务端按素材目录顺序决定下一首。
    serverCatalogV2_->setPlaylistSource([this]() {
        std::vector<servercatalog::ServerRoomCatalog::PlaylistEntry> entries;
        const std::uint32_t revision =
            static_cast<std::uint32_t>(fileRevision());
        for (const fileserver::MaterialEntry& item : fileMaterials()) {
            servercatalog::ServerRoomCatalog::PlaylistEntry entry;
            entry.materialId = item.materialId;
            entry.materialHash = item.sha256;
            entry.revision = revision;
            entries.push_back(std::move(entry));
        }
        return entries;
    });

    serverCatalogV2_->start(roomIds_);
    service_.setRoomAdmission(serverCatalogV2_.get());
    service_.setRoomCommandQueue(serverCatalogV2_.get());
    service_.setRoomSwitchCoordinator(serverCatalogV2_.get());
    service_.setRoomEventSink(serverCatalogV2_->lifecycleSink());
    logStatus(QStringLiteral("新栈 Catalog 已装配，房间数 %1")
                  .arg(static_cast<int>(serverCatalogV2_->roomCount())));
}

void ServerCore::stopServerCatalogV2()
{
    if (serverCatalogV2_ != nullptr) {
        serverCatalogV2_->stop();
        serverCatalogV2_.reset();
    }
    if (sessionExceptionQueueV2_ != nullptr) {
        sessionExceptionQueueV2_->stopAndJoin();
        sessionExceptionQueueV2_.reset();
    }
    roomTransportV2_.reset();
    exceptionLogSinkV2_.reset();
}

bool ServerCore::startListening()
{
    const QHostAddress address = bindAddress_.isEmpty()
        ? QHostAddress::Any
        : QHostAddress(bindAddress_);
    quint16 requested = controlPort_;
    if (requested == 0) {
        requested = 19100;
    }
    if (!isTcpPortFree(address, requested)) {
        requested = findFreeTcpPort(address, requested);
    }
    if (requested == 0 || !server_.listen(address, requested)) {
        listening_ = false;
        return false;
    }
    controlPort_ = server_.port();
    server_.setAutoTickInterval(50);
    listening_ = true;
    return true;
}

void ServerCore::startBackupListener()
{
    if (controlPort_ == 0 || controlPort_ == 65535) {
        return;
    }
    const QHostAddress address = bindAddress_.isEmpty()
        ? QHostAddress::Any
        : QHostAddress(bindAddress_);
    // 备用端口从实际主端口 +1 起顺移，跳过文件/HTTP 等已占用业务端口。
    for (int candidate = static_cast<int>(controlPort_) + 1; candidate <= 65535;
         ++candidate) {
        const auto port = static_cast<quint16>(candidate);
        if (port == filePort_ || port == httpPort_) {
            continue;
        }
        if (server_.listenSecondary(address, port)) {
            return;
        }
    }
    logStatus(QStringLiteral("备用控制端口监听失败"));
}

void ServerCore::handleMaterialSelect(protocol::RoomId roomId, protocol::Role role,
                                      protocol::Guid sessionId,
                                      const std::string& materialHash,
                                      std::uint32_t playlistIndex)
{
    if (serverCatalogV2_ == nullptr || role != protocol::Role::Host ||
        roomId == 0 || (materialHash.empty() &&
                        playlistIndex == protocol::MaterialSelect::kInvalidPlaylistIndex)) {
        SP_LOG_INFO(QStringLiteral("Room"),
                    QStringLiteral("忽略素材点选：catalog=%1 role=%2 room=%3 hash=%4 index=%5")
                        .arg(serverCatalogV2_ != nullptr ? 1 : 0)
                        .arg(static_cast<int>(role))
                        .arg(static_cast<int>(roomId))
                        .arg(utf8(materialHash).left(12))
                        .arg(playlistIndex));
        return;
    }
    const auto& materials = fileMaterials();
    const fileserver::MaterialEntry* entry = nullptr;
    std::uint32_t index = playlistIndex;
    if (playlistIndex != protocol::MaterialSelect::kInvalidPlaylistIndex) {
        if (playlistIndex >= materials.size()) {
            SP_LOG_INFO(QStringLiteral("Room"),
                        QStringLiteral("素材点选索引越界：%1 size=%2")
                            .arg(playlistIndex)
                            .arg(materials.size()));
            return;
        }
        entry = &materials[playlistIndex];
    } else {
        entry = fileFind(materialHash);
        if (entry == nullptr) {
            SP_LOG_INFO(QStringLiteral("Room"),
                        QStringLiteral("素材点选未命中：%1")
                            .arg(utf8(materialHash).left(12)));
            return;
        }
        for (std::size_t i = 0; i < materials.size(); ++i) {
            if (materials[i].sha256 == entry->sha256) {
                index = static_cast<std::uint32_t>(i);
                break;
            }
        }
    }
    const protocol::RoomSnapshot snapshot = serverCatalogV2_->snapshot(roomId);
    // 空闲可直接准备；非空闲由 catalog 按部署模式裁决（Sync-Lock 允许停播后切换，
    // Follow 自动播放拒绝），此处不再提前拦截。
    protocol::Prepare prepare;
    prepare.epoch = snapshot.epoch;
    prepare.playbackId = snapshot.playbackId + 1;
    prepare.materialId = entry->materialId;
    prepare.materialHash = entry->sha256;
    prepare.playlistRevision = static_cast<std::uint32_t>(fileRevision());
    prepare.playlistIndex = index;
    prepare.startPositionUs = 0;
    const servercatalog::RoomStatus status =
        serverCatalogV2_->selectMaterial(roomId, prepare);
    if (!status.ok()) {
        SP_LOG_INFO(QStringLiteral("Room"),
                    QStringLiteral("准备素材失败：%1")
                        .arg(QString::fromStdString(status.detail)));
        return;
    }
    (void)sessionId;
    SP_LOG_INFO(QStringLiteral("Room"),
                QStringLiteral("开始准备素材：%1")
                    .arg(QString::fromStdString(entry->materialId)));
}

void ServerCore::requestFileserverUpdate()
{
    QJsonObject object;
    object.insert(QStringLiteral("m"), QStringLiteral("spfs"));
    object.insert(QStringLiteral("v"), 1);
    object.insert(QStringLiteral("cmd"), QStringLiteral("update"));
    object.insert(QStringLiteral("id"), static_cast<int>(++fileserverUpdateId_));
    if (!config_.fileserverToken.isEmpty()) {
        object.insert(QStringLiteral("token"), config_.fileserverToken);
    }
    QUdpSocket socket;
    const QHostAddress address(config_.fileserverUdpHost);
    const QByteArray data = QJsonDocument(object).toJson(QJsonDocument::Compact);
    if (socket.writeDatagram(data, address, config_.fileserverUdpPort) < 0) {
        logStatus(QStringLiteral("素材更新指令发送失败：%1").arg(socket.errorString()));
    } else {
        logStatus(QStringLiteral("已发送素材更新指令到 %1:%2")
                      .arg(config_.fileserverUdpHost)
                      .arg(config_.fileserverUdpPort));
    }
}

void ServerCore::watchSourceDirectories()
{
    const QDir root(config_.materialDir);
    const QStringList directories{
        root.filePath(QStringLiteral("files")),
        root.filePath(QStringLiteral("lighting/files")),
    };
    for (const QString& directory : directories) {
        QDir().mkpath(directory);
        if (QFileInfo(directory).isDir() && !sourceWatcher_.directories().contains(directory)) {
            sourceWatcher_.addPath(directory);
        }
    }
}

const std::vector<fileserver::MaterialEntry>& ServerCore::fileMaterials() const
{
    return materialLibrary_.materials();
}

const std::vector<fileserver::MaterialEntry>& ServerCore::fileLightingMaterials() const
{
    return materialLibrary_.lightingMaterials();
}

std::uint64_t ServerCore::fileRevision() const
{
    return materialLibrary_.revision();
}

std::uint64_t ServerCore::fileLightingRevision() const
{
    return materialLibrary_.lightingRevision();
}

const fileserver::MaterialEntry* ServerCore::fileFind(
    const std::string& materialHash) const
{
    return materialLibrary_.find(materialHash);
}

const fileserver::MaterialEntry* ServerCore::fileFindAny(
    const std::string& materialHash) const
{
    return materialLibrary_.findAny(materialHash);
}

bool ServerCore::rescanFiles(std::string& error)
{
    (void)error;
    requestFileserverUpdate();
    return true;
}

bool ServerCore::rescanLightingFiles(std::string& error)
{
    (void)error;
    requestFileserverUpdate();
    return true;
}

bool ServerCore::deleteFileMaterial(const std::string& sha256, std::string& error)
{
    const std::string hash = lowerHash(sha256);
    std::vector<fileserver::MaterialEntry> matches;
    for (const fileserver::MaterialEntry& entry : materialLibrary_.materials()) {
        if (lowerHash(entry.sha256) == hash) {
            matches.push_back(entry);
        }
    }
    if (matches.empty()) {
        error = "素材不存在";
        return false;
    }
    const QDir filesDir(QDir(config_.materialDir).filePath(QStringLiteral("files")));
    bool removed = false;
    for (const fileserver::MaterialEntry& entry : matches) {
        const QString path = filesDir.filePath(QString::fromStdString(entry.materialId));
        if (!QFileInfo(path).isFile()) {
            continue;
        }
        if (!QFile::remove(path)) {
            error = "无法删除素材文件：" + QFileInfo(path).fileName().toStdString();
            return false;
        }
        removed = true;
    }
    if (!removed) {
        error = "素材源文件不存在";
        return false;
    }
    requestFileserverUpdate();
    return true;
}

bool ServerCore::deleteFileEntry(const std::string& materialId, std::string& error)
{
    const QString path =
        QDir(QDir(config_.materialDir).filePath(QStringLiteral("files")))
            .filePath(QString::fromStdString(materialId));
    if (!QFileInfo(path).isFile()) {
        error = "素材源文件不存在";
        return false;
    }
    if (!QFile::remove(path)) {
        error = "无法删除素材文件";
        return false;
    }
    requestFileserverUpdate();
    return true;
}

bool ServerCore::deleteLightingFileEntry(const std::string& entryId, std::string& error)
{
    const QString id = QString::fromStdString(entryId);
    const auto& entries = materialLibrary_.lightingMaterials();
    const bool known = std::any_of(entries.begin(), entries.end(),
                                   [&](const fileserver::MaterialEntry& entry) {
                                       return entry.materialId == entryId;
                                   });
    if (!known) {
        error = "灯光文件不存在";
        return false;
    }
    const QDir filesDir(QDir(config_.materialDir).filePath(QStringLiteral("lighting/files")));
    QString target = filesDir.filePath(id);
    if (!QFileInfo::exists(target)) {
        // 灯光 id 通常是去扩展名的文件名，按基名匹配实际文件。
        const QFileInfoList files = filesDir.entryInfoList(QDir::Files | QDir::NoSymLinks);
        for (const QFileInfo& info : files) {
            if (info.completeBaseName() == id || info.fileName() == id) {
                target = info.absoluteFilePath();
                break;
            }
        }
    }
    if (!QFileInfo(target).isFile()) {
        error = "灯光源文件不存在";
        return false;
    }
    if (!QFile::remove(target)) {
        error = "无法删除灯光文件";
        return false;
    }
    requestFileserverUpdate();
    return true;
}

bool ServerCore::syncFilesFromFolder(std::string& error)
{
    (void)error;
    requestFileserverUpdate();
    return true;
}

bool ServerCore::syncLightingFilesFromFolder(std::string& error)
{
    (void)error;
    requestFileserverUpdate();
    return true;
}

bool ServerCore::importFileMaterial(const std::string& nativePath,
                                    const std::string& materialId,
                                    fileserver::MaterialEntry& entry,
                                    std::string& error)
{
    (void)nativePath;
    (void)materialId;
    (void)entry;
    error = "素材导入由独立 sp_fileserver 或管理端负责";
    return false;
}

bool ServerCore::commitFileMaterials(std::vector<fileserver::MaterialEntry> entries,
                                     std::string& error)
{
    (void)entries;
    error = "素材导入由独立 sp_fileserver 或管理端负责";
    return false;
}



void ServerCore::startHttpListener()
{
    httpServer_ = std::make_unique<http::HttpServer>();
    // 旧管理路由不再装配；HTTP 只保留 Web UI 承载与 /api/v1 状态只读接口。
    httpServer_->setHandler(
        [this](const http::HttpRequest& request) {
            return handleStateRequest(request);
        });
    if (config_.uiKind == serverui::UiKind::Web && uiHttpPort_ != 0) {
        startWebUiHttpListener();
    } else if (adminPort_ != 0) {
        startAdminListener();
    }
}

void ServerCore::startAdminListener()
{
    if (httpServer_ == nullptr || adminPort_ == 0) {
        return;
    }
    const QString address = config_.adminBindAddress.isEmpty()
        ? QStringLiteral("127.0.0.1")
        : config_.adminBindAddress;
    if (httpServer_->listen(address, adminPort_)) {
        httpPort_ = httpServer_->port();
    }
}

void ServerCore::startWebUiHttpListener()
{
    if (httpServer_ == nullptr || uiHttpPort_ == 0) {
        return;
    }
    if (httpServer_->listen(uiHttpBindAddress_, uiHttpPort_)) {
        httpPort_ = httpServer_->port();
    }
}

model::SyncState ServerCore::makeSyncState()
{
    const ServerViewData data = view();

    SyncStateInputs inputs;
    inputs.view = &data;
    inputs.serverEpoch = static_cast<std::uint64_t>(service_.serverEpoch());
    inputs.revision = ++syncStateRevision_;
    inputs.generatedAtMs = static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
    inputs.lightingEntries = lightingLibrarySet_ ? &lightingLibraryMessage_.entries : nullptr;
    inputs.lightingFiles = &fileLightingMaterials();
    inputs.lightingBindings = &lightingBindings_;
    inputs.lightingRevision = fileLightingRevision();
    return buildSyncState(inputs);
}

http::HttpResponse ServerCore::handleStateRequest(const http::HttpRequest& request)
{
    const std::string notFound = "{\"code\":\"not_found\"}";
    if (!syncStateJsonEnabled()) {
        // 回滚：关闭聚合状态接口，恢复旧版“仅 404”的 HTTP 行为。
        return http::HttpResponse::json(404, notFound);
    }
    const std::string& path = request.path;

    const bool knownPath = path == "/api/v1/state" || path == "/api/v1/materials" ||
        path == "/api/v1/lighting" || path == "/api/v1/state/materials" ||
        path == "/api/v1/state/lighting";
    protocol::RoomId roomId = 0;
    const bool knownRoomPath =
        parseRoomId(path, "/api/v1/rooms/", roomId) ||
        parseRoomId(path, "/api/v1/state/rooms/", roomId);
    if (!knownPath && !knownRoomPath) {
        return http::HttpResponse::json(404, notFound);
    }
    if (request.method != "GET") {
        return http::HttpResponse::json(405, "{\"code\":\"method_not_allowed\"}");
    }

    const model::SyncState state = makeSyncState();
    if (path == "/api/v1/state") {
        return http::HttpResponse::json(200, state.toJson());
    }
    if (path == "/api/v1/materials" || path == "/api/v1/state/materials") {
        return http::HttpResponse::json(200, state.materials.toJson());
    }
    if (path == "/api/v1/lighting" || path == "/api/v1/state/lighting") {
        return http::HttpResponse::json(200, state.lighting.toJson());
    }
    for (const model::RoomState& room : state.rooms) {
        if (room.room.roomId == roomId) {
            return http::HttpResponse::json(200, room.toJson());
        }
    }
    return http::HttpResponse::json(404, "{\"code\":\"room_not_found\"}");
}

ServerViewData ServerCore::view(protocol::RoomId observedRoom)
{
    (void)observedRoom;
    ServerViewData data;
    data.listening = listening_;
    data.bindAddress = bindAddress_;
    data.controlPort = controlPort_;
    data.backupPort = server_.secondaryPort();
    data.filePort = filePort_;
    data.adminPort = httpPort_;
    data.maxRooms = config_.maxRooms;
    data.maxHostsPerRoom = config_.maxHostsPerRoom;
    data.maxReplicasPerRoom = config_.maxReplicasPerRoom;
    data.materialDir = config_.materialDir;
    data.materialRevision = fileRevision();

    for (const fileserver::MaterialEntry& entry : fileMaterials()) {
        MaterialView material;
        material.materialId = utf8(entry.materialId);
        material.sha256 = utf8(entry.sha256);
        material.sizeBytes = entry.sizeBytes;
        material.inUse = false;
        data.materials.push_back(std::move(material));
    }

    data.roomIds = serverCatalogV2_ != nullptr ? serverCatalogV2_->roomIds() : roomIds_;
    for (const protocol::RoomId roomId : data.roomIds) {
        const protocol::RoomSnapshot snapshot = serverCatalogV2_->snapshot(roomId);
        RoomView room;
        room.roomId = roomId;
        room.phase = snapshot.phase;
        room.epoch = snapshot.epoch;
        room.playbackId = snapshot.playbackId;
        room.members = snapshot.members;
        // 新栈没有单独的“同步严格度”查询：未显式配置时按默认值展示。
        room.syncStrictness = gates_.syncStrictness >= 0
            ? static_cast<std::uint8_t>(gates_.syncStrictness)
            : 1;
        room.hasMaterial = snapshot.phase != protocol::Phase::Idle;
        room.materialId = utf8(snapshot.materialId);
        room.materialHash = utf8(snapshot.materialHash);
        if (const fileserver::MaterialEntry* entry =
                fileFindAny(snapshot.materialHash)) {
            room.materialSizeBytes = static_cast<qint64>(entry->sizeBytes);
        }
        room.positionUs = snapshot.positionUs;
        room.playlistLoop = snapshot.playlistLoop;
        room.playing = snapshot.playing;
        // 新栈没有 stale 标记：按未知处理，不伪造。
        room.stale = false;
        data.rooms.push_back(std::move(room));

        for (const session::ServerSessionInfo& info : service_.sessions(roomId)) {
            SessionView session;
            session.roomId = roomId;
            session.role = info.role;
            session.sessionId = info.sessionId;
            session.generation = info.generation;
            session.name = utf8(info.name);
            session.mac = utf8(info.mac);
            session.configJson = info.configJson;
            session.online = info.online;
            session.volumeSupported = info.volumeSupported;
            session.volumeKnown = info.volumeKnown;
            session.volume = info.volume;
            session.muted = info.muted;
            session.protocolMinor = info.protocolMinor;
            data.sessions.push_back(std::move(session));
        }
    }

    data.connectionCount = service_.connectionCount();
    const session::ServerSessionMetrics metrics = service_.metrics();
    data.sessionCounts.joins = metrics.joins;
    data.sessionCounts.joinRejected = metrics.joinRejected;

    if (lastConnectionCount_ != static_cast<int>(data.connectionCount)) {
        lastConnectionCount_ = static_cast<int>(data.connectionCount);
        logStatus(QStringLiteral("连接数变化：%1").arg(lastConnectionCount_));
    }
    if (!data.rooms.empty() && lastPhase_ != static_cast<int>(data.rooms.front().phase)) {
        lastPhase_ = static_cast<int>(data.rooms.front().phase);
        logStatus(QStringLiteral("房间 %1 阶段：%2")
                      .arg(data.rooms.front().roomId)
                      .arg(QString::fromUtf8(phaseName(data.rooms.front().phase))));
    }

    flushLightingLibrary(data.sessions);
    return data;
}

model::SyncState ServerCore::syncState()
{
    return makeSyncState();
}

std::vector<MaterialView> ServerCore::materialSnapshot()
{
    std::vector<MaterialView> materials;
    for (const fileserver::MaterialEntry& entry : fileMaterials()) {
        MaterialView material;
        material.materialId = utf8(entry.materialId);
        material.sha256 = utf8(entry.sha256);
        material.sizeBytes = entry.sizeBytes;
        material.inUse = false;
        materials.push_back(std::move(material));
    }
    return materials;
}

CommandResult ServerCore::relisten(const QString& bindAddress, quint16 port)
{
    server_.close();
    listening_ = false;
    bindAddress_ = bindAddress.trimmed();
    controlPort_ = port;
    if (!startListening()) {
        return {false, QStringLiteral("监听失败：%1:%2").arg(bindAddress_).arg(port)};
    }
    discoveryResponder_.setPorts(controlPort_, server_.secondaryPort(), filePort_,
                                 httpPort_, filePort_);
    return {true, listenerText()};
}

CommandResult ServerCore::setRoomMode(protocol::RoomId roomId, std::uint8_t mode)
{
    (void)roomId;
    (void)mode;
    // 新栈 Catalog 未暴露房间模式命令：明确拒绝，不伪造成功。
    return {false, QStringLiteral("当前新栈不支持房间模式设置")};
}

CommandResult ServerCore::manualStart(protocol::RoomId roomId)
{
    if (serverCatalogV2_ == nullptr) {
        return {false, QStringLiteral("新栈未启用，无法手动起播")};
    }
    const servercatalog::RoomStatus status = serverCatalogV2_->manualStart(roomId);
    return {status.ok(), QString::fromStdString(status.detail)};
}

bool ServerCore::kickSession(protocol::RoomId roomId, protocol::Role role,
                             protocol::Guid sessionId)
{
    return serverCatalogV2_ != nullptr &&
        serverCatalogV2_->kick(roomId, role, sessionId);
}

void ServerCore::setPortVolume(protocol::RoomId roomId, protocol::Role role,
                               protocol::Guid sessionId, int volume, bool muted)
{
    const int clamped = std::clamp(volume, 0, 100);
    (void)service_.setPortVolume(roomId, role, sessionId,
                                 static_cast<std::uint8_t>(clamped), muted);
}

void ServerCore::rescanMaterials()
{
    // R-15/R-20：会话层只转发；房间目录判房间级，管家判房内级，并负责全房重载。
    std::string reason;
    if (serverCatalogV2_ != nullptr && !serverCatalogV2_->canRefreshRooms(reason)) {
        logStatus(QStringLiteral("素材重扫被拒：%1").arg(utf8(reason)));
        return;
    }
    std::string error;
    if (!rescanFiles(error)) {
        logStatus(QStringLiteral("素材重扫失败：%1").arg(utf8(error)));
        return;
    }
    // 独立 fileserver 重扫并写回 catalog.json 后，LocalMaterialLibrary 监听文件变化，
    // 再统一触发全房重载。
    logStatus(QStringLiteral("已请求独立文件服务重扫素材库"));
}

CommandResult ServerCore::deleteMaterial(const QString& sha256)
{
    std::string error;
    const std::string hash = lowerHash(sha256.trimmed().toStdString());
    if (!deleteFileMaterial(hash, error)) {
        return {false, utf8(error)};
    }
    return {true, QStringLiteral("素材已删除")};
}

bool ServerCore::importMaterial(const QString& path)
{
    const QFileInfo source(path);
    if (!source.isFile()) {
        return false;
    }
    const QString filesDirectory =
        QDir(config_.materialDir).filePath(QStringLiteral("files"));
    if (!QDir().mkpath(filesDirectory)) {
        return false;
    }
    const QDir filesDir(filesDirectory);
    QString name = source.fileName();
    QString target = filesDir.filePath(name);
    if (QFileInfo(target).absoluteFilePath() == source.absoluteFilePath()) {
        return true; // 已经在库内，无需重复复制。
    }
    if (QFileInfo::exists(target)) {
        if (QFileInfo(target).size() == source.size()) {
            return true; // 同名同大小视为已导入。
        }
        // 同名不同内容：追加序号，避免覆盖已有素材。
        const QString base = source.completeBaseName();
        const QString suffix = source.suffix();
        int index = 1;
        do {
            name = suffix.isEmpty()
                ? QStringLiteral("%1 (%2)").arg(base).arg(index)
                : QStringLiteral("%1 (%2).%3").arg(base).arg(index).arg(suffix);
            target = filesDir.filePath(name);
            ++index;
        } while (QFileInfo::exists(target) && index < 1000);
    }
    return QFile::copy(source.absoluteFilePath(), target);
}

void ServerCore::startMaterialImport(const QStringList& inputs)
{
    if (materialImportRunning_) {
        logStatus(QStringLiteral("素材导入已在进行中"));
        return;
    }
    QStringList files;
    for (const QString& input : inputs) {
        const QFileInfo info(input);
        if (info.isDir()) {
            files.append(collectFolderMedia(info.absoluteFilePath()));
        } else if (info.isFile() && isMediaFile(info.fileName())) {
            files.append(info.absoluteFilePath());
        }
    }
    files.removeDuplicates();
    if (files.isEmpty()) {
        logStatus(QStringLiteral("没有可导入的素材文件"));
        return;
    }
    if (materialImportThread_.joinable()) {
        materialImportThread_.join();
    }
    materialImportRunning_ = true;
    logStatus(QStringLiteral("开始导入素材：%1 个文件").arg(files.size()));
    materialImportThread_ = std::thread([this, files] {
        int imported = 0;
        int failed = 0;
        for (const QString& file : files) {
            if (importMaterial(file)) {
                ++imported;
            } else {
                ++failed;
            }
        }
        QMetaObject::invokeMethod(
            this,
            [this, imported, failed] {
                materialImportRunning_ = false;
                // 导入完成后统一补发一次 update，让 fileserver 重扫并通知客户端。
                if (imported > 0) {
                    requestFileserverUpdate();
                }
                logStatus(QStringLiteral("素材导入完成：成功 %1 个，失败 %2 个")
                              .arg(imported)
                              .arg(failed));
            },
            Qt::QueuedConnection);
    });
}

void ServerCore::addUsbMaterials()
{
    QStringList files;
    for (const QStorageInfo& storage : QStorageInfo::mountedVolumes()) {
        if (!storage.isValid() || !storage.isReady() || !isRemovableVolume(storage)) {
            continue;
        }
        const QString directory = QDir(storage.rootPath()).filePath(QStringLiteral("files"));
        if (!QDir(directory).exists()) {
            continue;
        }
        files.append(collectFolderMedia(directory));
    }
    files.removeDuplicates();
    if (files.isEmpty()) {
        logStatus(QStringLiteral("未检测到U盘素材（U盘根目录需包含 files 文件夹）"));
        return;
    }
    startMaterialImport(files);
}

void ServerCore::setLightingLibrary(protocol::LightingLibrary message)
{
    lightingLibraryMessage_ = std::move(message);
    lightingLibrarySet_ = true;
    lightingLibrarySent_.clear();
}

void ServerCore::flushLightingLibrary(const std::vector<SessionView>& sessions)
{
    if (!lightingLibrarySet_) {
        return;
    }
    for (const SessionView& session : sessions) {
        if (session.protocolMinor < 2 || !session.online) {
            continue;
        }
        const QString key = QStringLiteral("%1:%2:%3:%4")
                                .arg(session.roomId)
                                .arg(static_cast<int>(session.role))
                                .arg(QString::fromStdString(
                                    protocol::guidToHex(session.sessionId)))
                                .arg(session.generation);
        if (lightingLibrarySent_.contains(key)) {
            continue;
        }
        if (service_.sendToSession(session.roomId, session.role, session.sessionId,
                                   lightingLibraryMessage_)) {
            lightingLibrarySent_.insert(key);
        }
    }
}

void ServerCore::logStatus(const QString& text)
{
    std::fprintf(stderr, "[ServerCore] %s\n", text.toUtf8().constData());
}

QString ServerCore::listenerText() const
{
    return QStringLiteral("%1:%2")
        .arg(bindAddress_.isEmpty() ? QStringLiteral("0.0.0.0") : bindAddress_)
        .arg(controlPort_);
}

protocol::DiscoveryState ServerCore::buildDiscoveryState()
{
    protocol::DiscoveryState state;
    state.serverId = config_.nodeId.toStdString();
    state.name = config_.nodeId.toStdString();
    state.controlPort = controlPort_;
    state.backupPort = server_.secondaryPort();
    state.filePort = filePort_;
    state.httpPort = httpPort_;
    // 单 FileServer 同时承载素材与灯光，灯光端口直接等于文件端口。
    // 依据：docs/architecture/server-discovery.md §2、§9；
    //       docs/开发进度交接-20261129.md §二。
    state.lightingFilePort = filePort_;
    state.maxRooms = config_.maxRooms;
    state.maxHostsPerRoom = config_.maxHostsPerRoom;
    state.maxReplicasPerRoom = config_.maxReplicasPerRoom;

    const std::vector<protocol::RoomId> rooms =
        serverCatalogV2_ != nullptr ? serverCatalogV2_->roomIds() : roomIds_;
    for (const protocol::RoomId roomId : rooms) {
        const protocol::RoomSnapshot snapshot = serverCatalogV2_->snapshot(roomId);
        protocol::DiscoveryRoomState room;
        room.roomId = roomId;
        room.hostState = phaseKey(snapshot.phase);
        for (const session::ServerSessionInfo& info : service_.sessions(roomId)) {
            if (info.role == protocol::Role::Host) {
                room.hostPresent = true;
                room.hostOnline = info.online;
                room.hostName = info.name;
            } else {
                protocol::DiscoveryReplicaState replica;
                replica.name = info.name;
                replica.online = info.online;
                replica.state = room.hostState;
                room.replicas.push_back(std::move(replica));
                if (info.online) {
                    ++room.replicaOnlineCount;
                }
            }
        }
        room.replicaCount = static_cast<std::uint16_t>(room.replicas.size());
        state.rooms.push_back(std::move(room));
    }
    return state;
}

} // namespace syncplayer::servercore
