#include "control/RoomManager.h"

#include <QCommandLineParser>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <cstdio>

#include "SharePanel/Codec/AvEventCodec.h"
#include "SharePanel/Core/Types.h"
#include "SharePanel/File/FileTransferProtocol.h"
#include "config/JsonConfig.h"
#include "control/ManagementLog.h"
#include "control/PlayerCommandCodec.h"
#include "control/PlayerFrameModel.h"
#include "control/RoomMediaLayout.h"
#include "integration/GroupServerEmbedder.h"
#include "syncplayer/storage/MemoryRoomStateStore.h"
#include "syncplayer/transport/MonoClock.h"
#ifdef SPGS_WITH_SQLITE
#  include "syncplayer/storage/SqliteRoomStateStore.h"
#endif

namespace spgs::control {

namespace {

using spgs::config::optionPortStrict;
using spgs::config::optionUInt;
using spgs::config::optionUIntStrict;
using spgs::config::optionValue;

DeviceAddressResolver makeDeviceAddressResolver()
{
    return [](const std::string& address, spgs::control::DeviceAddress* out) {
        const auto slash = address.find('/');
        if (slash == std::string::npos || slash == 0 ||
            slash + 1 >= address.size()) {
            return false;
        }
        std::size_t consumed = 0;
        const unsigned long parsed =
            std::stoul(address.substr(0, slash), &consumed);
        if (consumed != slash || parsed == 0) {
            return false;
        }
        out->groupId = static_cast<std::uint32_t>(parsed);
        out->primaryGuid = address.substr(slash + 1);
        return true;
    };
}

int hexNibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

} // namespace

RoomManager::RoomManager(spgs::config::RoomConfig config)
    : sc::groupserver::GroupServerUnit(
          kIdentity, config.groupId,
          QStringLiteral("room-%1").arg(config.roomId)),
      config_(std::move(config))
{
}

RoomManager::~RoomManager()
{
    close();
}

QJsonObject RoomManager::statusExtras() const
{
    QJsonObject object;
    object.insert(QStringLiteral("roomId"), static_cast<qint64>(config_.roomId));
    object.insert(QStringLiteral("clientPort"), clientPort_);
    object.insert(QStringLiteral("controlPort"), controlPort_);
    object.insert(QStringLiteral("mediaRoot"), mediaRoot_);
    object.insert(QStringLiteral("deviceAddress"),
                  QString::fromStdString(deviceAddress_));
    object.insert(QStringLiteral("uplinkEnabled"), uplinkEnabled_);
    return object;
}

std::string RoomManager::start(const StartOptions& options)
{
    const QJsonObject& cfg = config_.values;
    QCommandLineParser emptyParser;
    const QCommandLineParser& parser =
        options.parser ? *options.parser : emptyParser;
    const std::string roomTag = "room group=" + std::to_string(config_.groupId) +
                                " roomId=" + std::to_string(config_.roomId);

    const QString stateDb = spgs::config::optionValue(
        parser, "state-db", "SHAREPANEL_PLAYER_GS_STATE_DB", cfg, "stateDb",
        QString::fromStdString(options.dataRoot) + QStringLiteral("/state/rooms.db"));
    QDir().mkpath(QFileInfo(stateDb).absolutePath());

#ifdef SPGS_WITH_SQLITE
    auto sqliteStore = std::make_unique<syncplayer::storage::SqliteRoomStateStore>(
        stateDb.toStdString());
    const syncplayer::storage::StoreResult opened = sqliteStore->open();
    if (opened.status != syncplayer::storage::StoreStatus::Ok) {
        return roomTag + ": room state db open failed: " + opened.detail;
    }
    stateStore_ = std::move(sqliteStore);
#else
    stateStore_ = std::make_unique<syncplayer::storage::MemoryRoomStateStore>();
#endif

    rooms_ = std::make_unique<syncplayer::room::RoomPlaybackService>(*stateStore_);
    sessions_ = std::make_unique<syncplayer::session::SessionService>(
        *rooms_, syncplayer::session::SessionServiceConfig{});
    arbiter_ = std::make_unique<spgs::control::CommandArbiter>(
        *rooms_, config_.groupId, config_.roomId, makeDeviceAddressResolver());
    rooms_->attachSessions(*sessions_);
    if (options.assets) {
        rooms_->attachLightingAssets(*options.assets);
    }
    if (options.bindings) {
        rooms_->attachLightingBindings(*options.bindings);
    }
    std::string detail;
    const QString roomConfigPath = options.roomConfigPath.empty()
        ? QString::fromStdString(options.lightingDir) + QStringLiteral("/room-config.json")
        : QString::fromStdString(options.roomConfigPath);
    if (!rooms_->loadLightingConfigs(roomConfigPath.toStdString(), &detail)) {
        return roomTag + ": room lighting configs load failed: " + detail;
    }

    QString argumentError;
    quint16 clientPort = 0;
    if (!optionPortStrict(parser, "client-port", "SHAREPANEL_INTERMEDIATE_CLIENT_PORT",
                          cfg, "clientPort", 19100,
                          /*allowZero=*/false, &clientPort, &argumentError)) {
        return roomTag + ": " + argumentError.toStdString();
    }
    quint16 centerPort = 0;
    if (!optionPortStrict(parser, "center-port", "SHAREPANEL_INTERMEDIATE_CENTER_PORT",
                          cfg, "centerPort", 0,
                          /*allowZero=*/true, &centerPort, &argumentError)) {
        return roomTag + ": " + argumentError.toStdString();
    }
    quint16 pgPort = 0;
    if (!optionPortStrict(parser, "pg-port", "SHAREPANEL_PG_PORT",
                          cfg, "pgPort", 5432,
                          /*allowZero=*/false, &pgPort, &argumentError)) {
        return roomTag + ": " + argumentError.toStdString();
    }
    const QString dbPath = optionValue(
        parser, "db", "SHAREPANEL_DB", cfg, "db",
        QString::fromStdString(options.dataRoot) +
            QStringLiteral("/sharepanel_groups.sqlite3"));
    const QString dispatchToken = optionValue(
        parser, "dispatch-token", "SHAREPANEL_INTERMEDIATE_DISPATCH_TOKEN",
        cfg, "dispatchToken", {});
    const QString centerHost = optionValue(
        parser, "center-host", "SHAREPANEL_INTERMEDIATE_CENTER_HOST",
        cfg, "centerHost", {});
    const QString centerAccount = optionValue(
        parser, "center-account", "SHAREPANEL_INTERMEDIATE_CENTER_ACCOUNT",
        cfg, "account", {});
    const QString centerGuid = optionValue(
        parser, "center-guid", "SHAREPANEL_INTERMEDIATE_CENTER_GUID",
        cfg, "guid", {});
    const QString centerPassword = optionValue(
        parser, "center-password", "SHAREPANEL_INTERMEDIATE_CENTER_PASSWORD",
        cfg, "password", {});
    const QString centerClientHost = optionValue(
        parser, "client-host", "SHAREPANEL_INTERMEDIATE_CLIENT_HOST",
        cfg, "centerClientHost", QStringLiteral("127.0.0.1"));
    const QString pgPassword = qEnvironmentVariableIsSet("SHAREPANEL_DB_PASSWORD")
        ? qEnvironmentVariable("SHAREPANEL_DB_PASSWORD")
        : qEnvironmentVariable("SHAREPANEL_PG_PASSWORD");

    spgs::integration::GroupServerEmbedOptions embed;
    embed.groupId = config_.groupId;
    embed.clientPort = clientPort;
    embed.dispatchToken = dispatchToken.toStdString();
    embed.databasePath = dbPath.toStdString();
    embed.databaseDriver = optionValue(
        parser, "db-driver", "SHAREPANEL_DB_DRIVER", cfg, "dbDriver",
        QStringLiteral("sqlite")).trimmed().toLower().toStdString();
    embed.postgres.host = optionValue(
        parser, "pg-host", "SHAREPANEL_PG_HOST", cfg, "pgHost",
        QStringLiteral("127.0.0.1")).toStdString();
    embed.postgres.port = pgPort;
    embed.postgres.databaseName = optionValue(
        parser, "pg-db", "SHAREPANEL_PG_DATABASE", cfg, "pgDb",
        QStringLiteral("sharepanel")).toStdString();
    embed.postgres.user = optionValue(
        parser, "pg-user", "SHAREPANEL_PG_USER", cfg, "pgUser", {}).toStdString();
    embed.postgres.password = pgPassword.toStdString();
    embed.postgres.sslMode = optionValue(
        parser, "pg-sslmode", "SHAREPANEL_PG_SSLMODE", cfg, "pgSslMode",
        QStringLiteral("prefer")).toStdString();
    embed.postgres.poolSize = static_cast<std::uint32_t>(optionUInt(
        parser, "pg-pool-size", "SHAREPANEL_PG_POOL_SIZE", cfg,
        "pgPoolSize", 8));
    embed.postgres.connectTimeoutMs = optionUInt(
        parser, "pg-connect-timeout-ms", "SHAREPANEL_PG_CONNECT_TIMEOUT_MS",
        cfg, "pgConnectTimeoutMs", 5000);
    uplinkEnabled_ = !centerHost.isEmpty() && centerPort != 0;
    embed.uplinkEnabled = uplinkEnabled_;
    embed.centerHost = centerHost.toStdString();
    embed.centerPort = centerPort;
    embed.centerAccount = centerAccount.toStdString();
    embed.centerGuid = centerGuid.toStdString();
    embed.centerPassword = centerPassword.toStdString();
    embed.centerClientHost = centerClientHost.toStdString();
    embed.managementPromotion = true;

    if (embed.dispatchToken.empty()) {
        return roomTag + ": dispatch-token is required";
    }
    if (embed.uplinkEnabled &&
        (embed.centerAccount.empty() || embed.centerGuid.empty() ||
         embed.centerPassword.empty() || embed.centerClientHost.empty())) {
        return roomTag + ": uplink requires center-account, center-guid, "
                         "center-password and client-host";
    }

    const auto embedded = spgs::integration::startEmbeddedGroupServer(embed, &groupServer_);
    if (!embedded.ok()) {
        return roomTag + ": start embedded group server failed: " + embedded.message;
    }
    clientPort_ = clientPort;

    quint16 controlPort = 0;
    if (!optionPortStrict(parser, "control-port", "SHAREPANEL_PLAYER_GS_CONTROL_PORT",
                          cfg, "controlPort", 9201,
                          /*allowZero=*/false, &controlPort, &argumentError)) {
        return roomTag + ": " + argumentError.toStdString();
    }
    controlPort_ = controlPort;
    expectedPlayersOverride_ = optionUInt(
        parser, "expected-players", "SHAREPANEL_PLAYER_GS_EXPECTED_PLAYERS",
        cfg, "expectedPlayers", 0);
    groupIdBase_ = optionUInt(
        parser, "group-id-base", "SHAREPANEL_PLAYER_GS_GROUP_ID_BASE",
        cfg, "groupIdBase", 1000);
    expectedUnitId_ = static_cast<int>(optionUInt(
        parser, "unit-id", "SHAREPANEL_PLAYER_GS_UNIT_ID",
        cfg, "unitId",
        sc::codec::avCodecUnitIdFromGroupId(config_.groupId, groupIdBase_)));
    const QString primaryGuid = optionValue(
        parser, "primary-guid", "SHAREPANEL_PLAYER_GS_PRIMARY_GUID",
        cfg, "primaryGuid", QStringLiteral("guid-primary-player"));
    deviceAddress_ = QStringLiteral("%1/%2")
        .arg(config_.groupId).arg(primaryGuid).toStdString();
    maxReplicasPerRoom_ = optionUInt(
        parser, "max-replicas-per-room", "SHAREPANEL_PLAYER_GS_MAX_REPLICAS_PER_ROOM",
        cfg, "maxReplicasPerRoom", spgs::config::kDefaultMaxReplicasPerRoom);
    spgs::control::PlayerStatusMonitorOptions monitorOptions;
    monitorOptions.groupId = config_.groupId;
    monitorOptions.roomId = config_.roomId;
    monitorOptions.maxReplicas = maxReplicasPerRoom_;
    monitorOptions.configuredPrimaryGuid = primaryGuid.toStdString();
    monitorOptions.statusTimeoutUs = static_cast<std::int64_t>(optionUInt(
        parser, "status-timeout-ms", "SHAREPANEL_PLAYER_GS_STATUS_TIMEOUT_MS",
        cfg, "statusTimeoutMs", 6000)) * 1000;
    statusMonitor_ = std::make_unique<spgs::control::PlayerStatusMonitor>(
        monitorOptions);
    statusTimer_ = new QTimer(options.app);
    QObject::connect(statusTimer_, &QTimer::timeout, options.app, [this]() {
        onStatusTick();
    });
    statusTimer_->start(500);

    const auto mediaLayout = spgs::control::ensureRoomMediaLayout(
        QString::fromStdString(options.dataRoot), config_.roomId, config_.groupId,
        QString::fromStdString(options.mediaBaseDir));
    if (!mediaLayout.ok()) {
        return roomTag + ": " + mediaLayout.error;
    }
    mediaRoot_ = mediaLayout.root;
    selfFileGuid_ = "player-gs-" + std::to_string(config_.groupId);
    frameRelay_ = std::make_unique<FrameRelay>();
    RoomFileBridgeOptions fileOptions;
    fileOptions.selfGuid = selfFileGuid_;
    // With localRoot set, FileTransferService ignores incomingDirectory and
    // writes all received files under localRoot; therefore localRoot is the
    // room's incoming/ folder, while outgoingRoot is the room's category root.
    fileOptions.localRoot = mediaLayout.incomingDir.toStdString();
    fileOptions.outgoingRoot = mediaRoot_.toStdString();
    fileTransfer_ = std::make_unique<RoomFileBridge>(
        fileOptions,
        [this](const std::string& peerGuid, const std::string& frame) -> bool {
            if (!groupServer_ || !statusMonitor_) {
                return false;
            }
            const std::uint64_t clientId = statusMonitor_->clientIdForGuid(peerGuid);
            if (clientId == 0) {
                return false;
            }
            const sc::Bytes wire(frame.begin(), frame.end());
            return groupServer_.sendTo(clientId, wire).ok();
        });
    fileTransfer_->setEventHandler(
        [this](const RoomFileEvent& event) {
            std::printf("[player-gs] group=%u file-event type=%d peer=%s path=%s "
                        "bytes=%llu/%llu error=%s\n",
                        config_.groupId, event.type,
                        event.peerGuid.c_str(), event.path.c_str(),
                        static_cast<unsigned long long>(event.transferredBytes),
                        static_cast<unsigned long long>(event.totalSize),
                        event.message.c_str());
            std::fflush(stdout);
            ManagementLog::instance().append(
                event.message.empty() ? QStringLiteral("INFO")
                                      : QStringLiteral("WARN"),
                QStringLiteral("FileServer"),
                QStringLiteral("group=%1 file-event type=%2 peer=%3 path=%4 "
                               "bytes=%5/%6 error=%7")
                    .arg(config_.groupId)
                    .arg(event.type)
                    .arg(QString::fromStdString(event.peerGuid))
                    .arg(QString::fromStdString(event.path))
                    .arg(event.transferredBytes)
                    .arg(event.totalSize)
                    .arg(QString::fromStdString(event.message)));
        });
    const QJsonObject replicaCfg = cfg.value(QStringLiteral("localReplica")).toObject();
    LocalReplicaOptions replicaOptions;
    replicaOptions.groupId = config_.groupId;
    replicaOptions.roomId = config_.roomId;
    replicaOptions.centerHost = centerHost.toStdString();
    replicaOptions.centerPort = centerPort;
    replicaOptions.dataRoot = options.dataRoot;
    replicaOptions.mediaRoot =
        QDir(mediaRoot_).filePath(QStringLiteral("replica-player")).toStdString();
    replicaOptions.enabled = replicaCfg.value(QStringLiteral("enabled")).toBool() ||
        parser.isSet(QStringLiteral("local-replica")) ||
        qEnvironmentVariableIsSet("SHAREPANEL_LOCAL_REPLICA_ACCOUNT");
    replicaOptions.account = optionValue(
        parser, "local-replica-account", "SHAREPANEL_LOCAL_REPLICA_ACCOUNT",
        replicaCfg, "account", {}).toStdString();
    replicaOptions.password = optionValue(
        parser, "local-replica-password", "SHAREPANEL_LOCAL_REPLICA_PASSWORD",
        replicaCfg, "password", {}).toStdString();
    replicaOptions.guid = optionValue(
        parser, "local-replica-guid", "SHAREPANEL_LOCAL_REPLICA_GUID",
        replicaCfg, "guid", {}).toStdString();
    if (replicaOptions.guid.empty() && !replicaOptions.account.empty()) {
        replicaOptions.guid = "guid-local-replica-" +
                              std::to_string(config_.groupId);
    }
    replicaOptions.name = optionValue(
        parser, "local-replica-name", "SHAREPANEL_LOCAL_REPLICA_NAME",
        replicaCfg, "name", {}).toStdString();
    replicaOptions.preview = optionValue(
        parser, "local-replica-preview", "SHAREPANEL_LOCAL_REPLICA_PREVIEW",
        replicaCfg, "preview", QStringLiteral("status-card")).toStdString();
    replicaOptions.previewAllPlayers =
        replicaCfg.value(QStringLiteral("previewAllPlayers")).toBool();
    replicaOptions.executable = optionValue(
        parser, "local-replica-executable",
        "SHAREPANEL_LOCAL_REPLICA_EXECUTABLE",
        replicaCfg, "executable", {}).toStdString();
    replicaOptions.restartDelayMs = static_cast<int>(optionUInt(
        parser, "local-replica-restart-ms",
        "SHAREPANEL_LOCAL_REPLICA_RESTART_MS",
        replicaCfg, "restartDelayMs", 2000));
    if (replicaOptions.enabled) {
        localReplica_ = std::make_unique<LocalReplicaSupervisor>(replicaOptions);
        std::string replicaError;
        if (!localReplica_->start(&replicaError)) {
            return roomTag + ": local replica start failed: " + replicaError;
        }
    }

    std::printf("[player-gs] room=%u roomId=%u media-root=%s codec device-address=%s "
                "unit-id=%d group-id-base=%u client-port=%u control-port=%u "
                "max-replicas=%u uplink=%d\n",
                config_.groupId, config_.roomId, mediaRoot_.toUtf8().constData(),
                deviceAddress_.c_str(), expectedUnitId_, groupIdBase_,
                static_cast<unsigned>(clientPort_),
                static_cast<unsigned>(controlPort_),
                maxReplicasPerRoom_, uplinkEnabled_ ? 1 : 0);
    std::fflush(stdout);
    ManagementLog::instance().append(
        QStringLiteral("INFO"), QStringLiteral("Service"),
        QStringLiteral("group=%1 room=%2 ready media-root=%3 "
                       "client-port=%4 control-port=%5 max-replicas=%6 uplink=%7")
            .arg(config_.groupId)
            .arg(config_.roomId)
            .arg(mediaRoot_)
            .arg(clientPort_)
            .arg(controlPort_)
            .arg(maxReplicasPerRoom_)
            .arg(uplinkEnabled_ ? 1 : 0));

    controlServer_ = new QTcpServer(options.app);
    QObject::connect(controlServer_, &QTcpServer::newConnection, options.app, [this]() {
        while (controlServer_->hasPendingConnections()) {
            auto* socket = controlServer_->nextPendingConnection();
            controlSockets_.append(socket);
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket]() {
                lineBuffers_[socket] += socket->readAll();
                int newline = -1;
                while ((newline = lineBuffers_[socket].indexOf('\n')) >= 0) {
                    const QByteArray line = lineBuffers_[socket].left(newline);
                    lineBuffers_[socket].remove(0, newline + 1);
                    if (line.trimmed().isEmpty()) {
                        continue;
                    }
                    const QByteArray reply =
                        handleControlLine(line, socket) + '\n';
                    socket->write(reply);
                    socket->flush();
                }
            });
            QObject::connect(socket, &QTcpSocket::disconnected, socket, [this, socket]() {
                controlSockets_.removeAll(socket);
                lineBuffers_.remove(socket);
                for (auto it = ackSockets_.begin(); it != ackSockets_.end(); ) {
                    if (it.value() == socket) {
                        it = ackSockets_.erase(it);
                    } else {
                        ++it;
                    }
                }
                socket->deleteLater();
            });
        }
    });
    if (!controlServer_->listen(QHostAddress::Any, controlPort_)) {
        return roomTag + ": listen on control port " +
               std::to_string(controlPort_) + " failed";
    }

    groupServer_.setDataObserver([this](std::uint64_t clientId,
                                        const sc::Bytes& payload) {
        handleBusinessPayload(clientId, payload);
    });
    groupServer_.setUplinkDataObserver([this](std::uint64_t clientId,
                                              const sc::Bytes& payload) {
        handleBusinessPayload(clientId, payload);
    });
    markStarted();
    setReady(true);
    return {};
}

PlayerStatusView RoomManager::statusView() const
{
    if (!statusMonitor_) {
        return {};
    }
    return statusMonitor_->view(groupServer_.stats().memberCount,
                                groupServer_.stats().uplinkConnected);
}

QString dispatchKey(const QString& batchId,
                    const QString& guid,
                    const QString& category,
                    const QString& path)
{
    return batchId + QLatin1Char('|') + guid + QLatin1Char('|') +
           category + QLatin1Char('|') + path;
}

void RoomManager::updateDispatchProgress(const QString& key,
                                         const DispatchProgressEntry& entry)
{
    QMutexLocker lock(&dispatchProgressMutex_);
    dispatchProgress_.insert(key, entry);
    // 仅保留最近 30 分钟的分发进度，避免长时间运行内存增长。
    const qint64 cutoff = QDateTime::currentMSecsSinceEpoch() - 30 * 60 * 1000;
    for (auto it = dispatchProgress_.begin(); it != dispatchProgress_.end();) {
        if (it->updatedAtMs < cutoff)
            it = dispatchProgress_.erase(it);
        else
            ++it;
    }
}

QJsonArray RoomManager::dispatchProgressJson(const QString& batchId) const
{
    QMutexLocker lock(&dispatchProgressMutex_);
    QJsonArray result;
    for (auto it = dispatchProgress_.constBegin();
         it != dispatchProgress_.constEnd(); ++it) {
        const auto& e = it.value();
        if (!batchId.isEmpty() && e.batchId != batchId)
            continue;
        result.append(QJsonObject{
            {QStringLiteral("batchId"), e.batchId},
            {QStringLiteral("groupId"), static_cast<qint64>(config_.groupId)},
            {QStringLiteral("roomId"), static_cast<qint64>(config_.roomId)},
            {QStringLiteral("guid"), e.guid},
            {QStringLiteral("category"), e.category},
            {QStringLiteral("path"), e.path},
            {QStringLiteral("state"), e.state},
            {QStringLiteral("ratio"), e.ratio},
            {QStringLiteral("error"), e.error},
            {QStringLiteral("updatedAtMs"), e.updatedAtMs}});
    }
    return result;
}

QByteArray RoomManager::handleControlLine(const QByteArray& input,
                                          QTcpSocket* requester)
{
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(input, &parseError);
    const std::string kind = doc.isObject()
        ? doc.object().value(QStringLiteral("kind")).toString().toStdString()
        : std::string{};
    if (kind == "file.command") {
        return handleFileCommand(input);
    }
    if (kind == "frame.query") {
        return frameRelay_->toJson();
    }
    if (kind == spgs::control::kKindStatusQuery) {
        return statusMonitor_->view(groupServer_.stats().memberCount,
                                    groupServer_.stats().uplinkConnected)
            .toJsonBytes();
    }
    return spgs::control::PlayerCommandCodec::encodeGroupAck(
        handleCommand(input, requester));
}

QByteArray RoomManager::handleFileCommand(const QByteArray& input)
{
    QJsonObject request;
    QJsonParseError parseError{};
    const QJsonDocument parsed = QJsonDocument::fromJson(input, &parseError);
    if (parsed.isObject()) {
        request = parsed.object();
    }
    QJsonObject response;
    response.insert(QStringLiteral("kind"), QStringLiteral("file.command.resp"));
    response.insert(QStringLiteral("groupId"), static_cast<qint64>(config_.groupId));
    response.insert(QStringLiteral("roomId"), static_cast<qint64>(config_.roomId));
    response.insert(QStringLiteral("requestId"),
                    request.value(QStringLiteral("requestId")));
    response.insert(QStringLiteral("op"), request.value(QStringLiteral("op")));
    response.insert(QStringLiteral("category"),
                    request.value(QStringLiteral("category")));
    response.insert(QStringLiteral("path"), request.value(QStringLiteral("path")));
    response.insert(QStringLiteral("targetGuid"),
                    request.value(QStringLiteral("targetGuid")));
    const QString batchId = request.value(QStringLiteral("batchId")).toString().trimmed().isEmpty()
        ? QUuid::createUuid().toString(QUuid::WithoutBraces)
        : request.value(QStringLiteral("batchId")).toString().trimmed();
    response.insert(QStringLiteral("batchId"), batchId);

    auto fail = [&](const QString& error) {
        response.insert(QStringLiteral("ok"), false);
        response.insert(QStringLiteral("error"), error);
        return QJsonDocument(response).toJson(QJsonDocument::Compact);
    };
    auto succeed = [&]() {
        response.insert(QStringLiteral("ok"), true);
        response.insert(QStringLiteral("error"), QString());
        return QJsonDocument(response).toJson(QJsonDocument::Compact);
    };

    // 轻量分发通知：不经过音视频房间媒体目录中转，由主播/分播各自直连文件服务器拉取。
    if (request.value(QStringLiteral("op")).toString().trimmed().toLower()
        == QStringLiteral("fileserver-pull")) {
        const QString targetGuid =
            request.value(QStringLiteral("targetGuid")).toString().trimmed();
        const QString roomDir =
            request.value(QStringLiteral("roomDir")).toString().trimmed();
        const QString fileserverGuid =
            request.value(QStringLiteral("fileserverGuid")).toString().trimmed();
        const QString host =
            request.value(QStringLiteral("fileserverHost")).toString().trimmed();
        const int port = request.value(QStringLiteral("fileserverPort")).toInt(19605);
        const QJsonArray files = request.value(QStringLiteral("files")).toArray();
        QRegularExpression roomDirRe(QStringLiteral("^room-\\d+-\\d+$"));
        if (!roomDirRe.match(roomDir).hasMatch() || fileserverGuid.isEmpty() ||
            host.isEmpty() || port <= 0 || port > 65535 || files.isEmpty()) {
            return fail(QStringLiteral("invalid fileserver-pull request"));
        }
        for (const QJsonValue& value : files) {
            const QJsonObject item = value.toObject();
            const QString category = item.value(QStringLiteral("category")).toString();
            const QString path = item.value(QStringLiteral("path")).toString();
            if (category != QStringLiteral("音频") &&
                category != QStringLiteral("视频") &&
                category != QStringLiteral("灯光")) {
                return fail(QStringLiteral("invalid category in fileserver-pull"));
            }
            if (path.isEmpty() || path.contains(QLatin1Char('/')) ||
                path.contains(QLatin1Char('\\')) || path.contains(QStringLiteral(".."))) {
                return fail(QStringLiteral("invalid file path in fileserver-pull"));
            }
        }
        if (!statusMonitor_ || targetGuid.isEmpty()) {
            return fail(QStringLiteral("targetGuid is required"));
        }
        const std::uint64_t clientId =
            statusMonitor_->clientIdForGuid(targetGuid.toStdString());
        if (clientId == 0) {
            return fail(QStringLiteral("target player is not online in this room"));
        }
        QJsonObject notify;
        notify.insert(QStringLiteral("schemaVersion"), 1);
        notify.insert(QStringLiteral("kind"), QStringLiteral("fileserver.pull.req"));
        notify.insert(QStringLiteral("batchId"), batchId);
        notify.insert(QStringLiteral("groupId"), static_cast<qint64>(config_.groupId));
        notify.insert(QStringLiteral("roomId"), static_cast<qint64>(config_.roomId));
        notify.insert(QStringLiteral("roomDir"), roomDir);
        notify.insert(QStringLiteral("fileserverHost"), host);
        notify.insert(QStringLiteral("fileserverPort"), port);
        notify.insert(QStringLiteral("fileserverGuid"), fileserverGuid);
        notify.insert(QStringLiteral("files"), files);
        std::string sendError;
        const sc::Bytes wire = spgs::control::PlayerCommandCodec::wrapJson(
            QJsonDocument(notify).toJson(QJsonDocument::Compact), &sendError);
        if (wire.empty()) {
            return fail(QString::fromStdString(
                sendError.empty() ? "failed to encode fileserver-pull notice" : sendError));
        }
        const auto sent = groupServer_.sendTo(clientId, wire);
        if (!sent.ok()) {
            return fail(QString::fromStdString(
                sent.message.empty() ? "failed to send fileserver-pull notice" : sent.message));
        }
        // 预置文件级初始进度，页面可在播放器回执到达前先显示 0% 的浮动卡片。
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        for (const QJsonValue& value : files) {
            const QJsonObject item = value.toObject();
            DispatchProgressEntry entry;
            entry.batchId = batchId;
            entry.guid = targetGuid;
            entry.category = item.value(QStringLiteral("category")).toString();
            entry.path = item.value(QStringLiteral("path")).toString();
            entry.state = QStringLiteral("pending");
            entry.ratio = 0.0;
            entry.updatedAtMs = nowMs;
            updateDispatchProgress(
                dispatchKey(batchId, targetGuid, entry.category, entry.path), entry);
        }
        response.insert(QStringLiteral("dispatched"), true);
        response.insert(QStringLiteral("fileCount"), static_cast<int>(files.size()));
        return succeed();
    }

    if (!fileTransfer_) {
        return fail(QStringLiteral("file transfer service is not ready"));
    }
    const QString op = request.value(QStringLiteral("op")).toString().trimmed().toLower();
    const QString category = normalizeMediaCategory(
        request.value(QStringLiteral("category")).toString());
    if (category.isEmpty()) {
        return fail(QStringLiteral("category must be one of 音频/视频/灯光"));
    }
    response.insert(QStringLiteral("category"), category);
    const QString relativePath = request.value(QStringLiteral("path")).toString().trimmed();
    const QString targetGuid = request.value(QStringLiteral("targetGuid")).toString().trimmed();

    if (op == QStringLiteral("list-local")) {
        const QString root = request.value(QStringLiteral("incoming")).toBool()
            ? QDir::cleanPath(QDir(mediaRoot_).filePath(
                  QStringLiteral("incoming/") + category))
            : QDir::cleanPath(QDir(mediaRoot_).filePath(category));
        if (root.isEmpty()) {
            return fail(QStringLiteral("invalid local directory"));
        }
        QDir dir(root);
        if (!dir.exists()) {
            return fail(QStringLiteral("local directory does not exist"));
        }
        QJsonArray entries;
        const auto files = dir.entryInfoList(
            QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo& info : files) {
            QJsonObject entry;
            entry.insert(QStringLiteral("path"), info.fileName());
            entry.insert(QStringLiteral("dir"), info.isDir());
            entry.insert(QStringLiteral("size"),
                         static_cast<qint64>(info.isFile() ? info.size() : 0));
            entries.append(entry);
        }
        response.insert(QStringLiteral("entries"), entries);
        return succeed();
    }

    if (!(op == QStringLiteral("list") && relativePath.isEmpty()) &&
        !validateMediaRelativePath(category, relativePath, nullptr)) {
        return fail(QStringLiteral("invalid relative path"));
    }
    const QString logical = relativePath.isEmpty()
        ? category
        : category + QStringLiteral("/") + relativePath;

    if (op == QStringLiteral("mkdir") ||
        op == QStringLiteral("delete")) {
        if (targetGuid.isEmpty()) {
            const QString absolute = resolveMediaPath(mediaRoot_, category, relativePath);
            if (absolute.isEmpty()) {
                return fail(QStringLiteral("invalid path"));
            }
            std::string error;
            bool ok = false;
            if (op == QStringLiteral("mkdir")) {
                ok = QDir().mkpath(absolute);
                error = ok ? std::string{} : "cannot create directory";
            } else {
                QFileInfo info(absolute);
                ok = info.isDir() ? QDir(absolute).removeRecursively()
                                  : QFile::remove(absolute);
                error = ok ? std::string{} : "cannot remove path";
            }
            if (!ok) {
                return fail(QString::fromStdString(error));
            }
            return succeed();
        }
        bool done = false;
        bool ok = false;
        std::string actionError;
        QEventLoop loop;
        const bool mkdir = op == QStringLiteral("mkdir");
        std::string sendError;
        if (!fileTransfer_->requestFileSystemAction(
                targetGuid.toStdString(), logical.toStdString(), mkdir,
                [&](bool res, const std::string& message) {
                    ok = res;
                    actionError = message;
                    done = true;
                    loop.quit();
                }, &sendError)) {
            return fail(QString::fromStdString(sendError));
        }
        QTimer::singleShot(4000, &loop, [&]() { loop.quit(); });
        loop.exec();
        if (!done) {
            return fail(QStringLiteral("file system action timed out"));
        }
        return ok ? succeed() : fail(QString::fromStdString(actionError));
    }

    if (targetGuid.isEmpty() && op != QStringLiteral("push")) {
        return fail(QStringLiteral("targetGuid is required"));
    }
    if (!statusMonitor_) {
        return fail(QStringLiteral("player status monitor is not ready"));
    }
    if (!targetGuid.isEmpty() &&
        statusMonitor_->clientIdForGuid(targetGuid.toStdString()) == 0) {
        return fail(QStringLiteral("target player is not online in this room"));
    }
    std::string transferId;
    std::string error;

    if (op == QStringLiteral("push")) {
        const QString source = resolveMediaPath(mediaRoot_, category, relativePath);
        if (source.isEmpty() || !QFileInfo::exists(source)) {
            return fail(QStringLiteral("local source file does not exist"));
        }
        QStringList targets;
        if (targetGuid.isEmpty()) {
            if (!statusMonitor_) {
                return fail(QStringLiteral("player status monitor is not ready"));
            }
            for (const auto& guid : statusMonitor_->onlineGuids()) {
                targets.append(QString::fromStdString(guid));
            }
            if (targets.isEmpty()) {
                return fail(QStringLiteral("no online player in this room"));
            }
        } else {
            targets.append(targetGuid);
        }
        QJsonArray pushed;
        for (const QString& target : targets) {
            transferId.clear();
            error.clear();
            if (!fileTransfer_->pushFile(target.toStdString(),
                                         source.toStdString(),
                                         logical.toStdString(),
                                         &transferId, &error)) {
                return fail(QString::fromStdString(
                    error.empty() ? "push failed" : error));
            }
            pushed.append(QString::fromStdString(transferId));
        }
        QJsonArray targetArray;
        for (const QString& target : targets) {
            targetArray.append(target);
        }
        response.insert(QStringLiteral("targetCount"), targets.size());
        response.insert(QStringLiteral("targets"), targetArray);
        response.insert(QStringLiteral("transferId"), pushed.first().toString());
        return succeed();
    }
    if (op == QStringLiteral("pull")) {
        const QString destination =
            resolveMediaPath(mediaRoot_ + QStringLiteral("/incoming"),
                             category, relativePath);
        if (destination.isEmpty()) {
            return fail(QStringLiteral("invalid destination path"));
        }
        if (!fileTransfer_->pullFile(targetGuid.toStdString(),
                                     logical.toStdString(),
                                     destination.toStdString(),
                                     &transferId, &error)) {
            return fail(QString::fromStdString(error));
        }
        response.insert(QStringLiteral("transferId"),
                        QString::fromStdString(transferId));
        return succeed();
    }
    if (op == QStringLiteral("list")) {
        bool done = false;
        bool ok = false;
        std::string listError;
        std::vector<RoomFileListEntry> entries;
        QEventLoop loop;
        if (!fileTransfer_->listDirectory(
                targetGuid.toStdString(), logical.toStdString(),
                [&](bool res, const std::string& message,
                    const std::vector<RoomFileListEntry>& found) {
                    ok = res;
                    listError = message;
                    entries = found;
                    done = true;
                    loop.quit();
                }, &error)) {
            return fail(QString::fromStdString(error));
        }
        QTimer::singleShot(4000, &loop, [&]() { loop.quit(); });
        loop.exec();
        if (!done) {
            return fail(QStringLiteral("remote list timed out"));
        }
        if (!ok) {
            return fail(QString::fromStdString(listError));
        }
        QJsonArray array;
        for (const auto& entry : entries) {
            QJsonObject item;
            item.insert(QStringLiteral("path"),
                        QString::fromStdString(entry.path));
            item.insert(QStringLiteral("size"),
                        static_cast<qint64>(entry.size));
            array.append(item);
        }
        response.insert(QStringLiteral("entries"), array);
        return succeed();
    }
    return fail(QStringLiteral("unsupported file.command op: ") + op);
}

spgs::control::GroupCommandAck RoomManager::handleCommand(
    const QByteArray& input, QTcpSocket* requester)
{
    if (statusMonitor_ && statusMonitor_->waitingNewPrimary()) {
        spgs::control::GroupCommandAck ack;
        ack.groupId = config_.groupId;
        ack.ok = false;
        ack.error = spgs::control::kPrimaryOfflineMessage;
        std::printf("[player-gs] group=%u command rejected: %s\n",
                    config_.groupId, ack.error.c_str());
        std::fflush(stdout);
        return ack;
    }
    QByteArray json = input;
    // 共享 AvEventCodec 解码：控制口也接受 LightShowServer 编码的 Modbus 帧。
    if (!json.startsWith('{')) {
        if (json.endsWith('\n')) json.chop(1);
        // 支持十六进制文本行（LightShowServer eventOutputHex 格式），
        // 避免 Modbus 帧中的 0x0A（如地址 0A）被按行分帧截断。
        QByteArray hexOnly;
        for (char c : json) {
            if (c != ' ' && c != '\t' && c != '\r') {
                hexOnly.append(c);
            }
        }
        bool isHex = hexOnly.size() >= 4 && hexOnly.size() % 2 == 0;
        for (int i = 0; isHex && i < hexOnly.size(); ++i) {
            if (hexNibble(hexOnly.at(i)) < 0) isHex = false;
        }
        const QByteArray raw = isHex
            ? QByteArray::fromHex(hexOnly)
            : json;
        const sc::Bytes codecWire(raw.constBegin(), raw.constEnd());
        const auto av = sc::codec::AvEventCodec{}.decode(
            sc::codec::AvCodecProtocol::Auto, codecWire);
        if (!av.ok()) {
            spgs::control::GroupCommandAck ack;
            ack.groupId = config_.groupId;
            ack.ok = false;
            ack.error = std::string("av codec decode failed: ") +
                        sc::errorName(av.error);
            return ack;
        }
        if (expectedUnitId_ > 0 && av.value.unitId != 0 &&
            av.value.unitId != expectedUnitId_) {
            spgs::control::GroupCommandAck ack;
            ack.groupId = config_.groupId;
            ack.ok = false;
            ack.error = "unitId does not match this group device address";
            return ack;
        }
        spgs::control::PlayerCommand converted;
        converted.seq = ++codecSeq_;
        converted.deviceAddress = deviceAddress_;
        converted.groupId = config_.groupId;
        converted.cardId = av.value.cardId ? av.value.cardId : "";
        converted.action = av.value.apiName ? av.value.apiName : "";
        converted.scope = "all";
        converted.params.insert(QStringLiteral("event"), av.value.event);
        converted.params.insert(QStringLiteral("value"), av.value.value);
        converted.params.insert(QStringLiteral("unitId"), av.value.unitId);
        if (converted.action == "rate") {
            converted.params.insert(QStringLiteral("value"),
                                    av.value.value / 10.0);
        } else if (converted.action == "seek") {
            converted.params.insert(QStringLiteral("positionUs"),
                                    av.value.value);
        } else if (converted.action == "load_media") {
            converted.params.insert(QStringLiteral("materialId"),
                                    QString::number(av.value.value));
        }
        json = spgs::control::PlayerCommandCodec::encodeRequest(converted);
    }
    spgs::control::PlayerCommand command;
    std::string decodeError;
    const sc::Bytes wire = spgs::control::PlayerCommandCodec::wrapJson(json);
    const bool decoded = spgs::control::PlayerCommandCodec::decodeRequest(
        wire, &command, &decodeError);
    const auto arbitration =
        decoded ? arbiter_->arbitrate(command)
                : spgs::control::ArbitrationResult{false, decodeError, {}, {}};
    if (arbitration.ok) {
        groupServer_.broadcast(arbitration.eventWire);
        ackCollector_.remove(command.seq);
        if (requester) {
            ackSockets_.insert(static_cast<qint64>(command.seq), requester);
        }
    }
    spgs::control::GroupCommandAck groupAck;
    groupAck.seq = decoded ? command.seq : 0;
    groupAck.groupId = config_.groupId;
    groupAck.cardId = decoded ? command.cardId : "";
    groupAck.ok = arbitration.ok;
    groupAck.error = arbitration.error;
    std::printf("[player-gs] group=%u command seq=%llu card=%s ok=%d error=%s "
                "members=%zu\n",
                config_.groupId,
                static_cast<unsigned long long>(groupAck.seq),
                groupAck.cardId.c_str(), groupAck.ok ? 1 : 0,
                groupAck.error.c_str(), groupServer_.stats().memberCount);
    std::fflush(stdout);
    ManagementLog::instance().append(
        groupAck.ok ? QStringLiteral("INFO") : QStringLiteral("ERROR"),
        QStringLiteral("Command"),
        QStringLiteral("group=%1 command seq=%2 card=%3 ok=%4 error=%5 members=%6")
            .arg(config_.groupId)
            .arg(groupAck.seq)
            .arg(QString::fromStdString(groupAck.cardId))
            .arg(groupAck.ok ? 1 : 0)
            .arg(QString::fromStdString(groupAck.error))
            .arg(groupServer_.stats().memberCount));
    return groupAck;
}

void RoomManager::emitControlLine(const QByteArray& json)
{
    const QByteArray line = json + '\n';
    for (QTcpSocket* target : controlSockets_) {
        target->write(line);
        target->flush();
    }
}

void RoomManager::emitGroupAck(const spgs::control::GroupCommandAck& ack)
{
    const QByteArray line =
        spgs::control::PlayerCommandCodec::encodeGroupAck(ack) + '\n';
    auto it = ackSockets_.find(static_cast<qint64>(ack.seq));
    if (it == ackSockets_.end() || !it.value()) {
        return;
    }
    QTcpSocket* target = it.value();
    ackSockets_.erase(it);
    if (controlSockets_.contains(target)) {
        target->write(line);
        target->flush();
    }
}

void RoomManager::handleFilePullProgress(const QByteArray& json,
                                         std::uint64_t clientId)
{
    QJsonParseError parseError{};
    const QJsonObject object = QJsonDocument::fromJson(json, &parseError).object();
    if (object.isEmpty())
        return;
    QString guid = object.value(QStringLiteral("guid")).toString().trimmed();
    if (guid.isEmpty() && statusMonitor_)
        guid = QString::fromStdString(statusMonitor_->guidForClientId(clientId));
    if (guid.isEmpty())
        return;
    const QString batchId = object.value(QStringLiteral("batchId")).toString().trimmed();
    const QString category = object.value(QStringLiteral("category")).toString();
    const QString path = object.value(QStringLiteral("path")).toString();
    const QString state = object.value(QStringLiteral("state")).toString();
    if (batchId.isEmpty() || category.isEmpty() || path.isEmpty() || state.isEmpty())
        return;
    DispatchProgressEntry entry;
    entry.batchId = batchId;
    entry.guid = guid;
    entry.category = category;
    entry.path = path;
    entry.state = state;
    entry.ratio = object.value(QStringLiteral("ratio")).toDouble(0.0);
    entry.error = object.value(QStringLiteral("error")).toString();
    entry.updatedAtMs = QDateTime::currentMSecsSinceEpoch();
    updateDispatchProgress(dispatchKey(batchId, guid, category, path), entry);
}

void RoomManager::handleAck(const sc::Bytes& payload)
{
    spgs::control::PlayerCommandAck ack;
    std::string error;
    if (!spgs::control::PlayerCommandCodec::decodeAck(payload, &ack, &error)) {
        return;
    }
    std::printf("[player-gs] group=%u ack seq=%llu player=%s ok=%d\n",
                config_.groupId, static_cast<unsigned long long>(ack.seq),
                ack.playerGuid.c_str(), ack.ok ? 1 : 0);
    std::fflush(stdout);
    const std::size_t expected = expectedPlayersOverride_ > 0
        ? static_cast<std::size_t>(expectedPlayersOverride_)
        : std::max<std::size_t>(1, groupServer_.stats().memberCount);
    const auto outcome = ackCollector_.record(ack, expected, config_.groupId);
    if (outcome.complete) {
        std::printf("[player-gs] group=%u group-ack seq=%llu ok=%d replies=%zu "
                    "error=%s\n",
                    config_.groupId,
                    static_cast<unsigned long long>(outcome.ack.seq),
                    outcome.ack.ok ? 1 : 0, outcome.ack.replies.size(),
                    outcome.ack.error.c_str());
        std::fflush(stdout);
        ManagementLog::instance().append(
            outcome.ack.ok ? QStringLiteral("INFO") : QStringLiteral("WARN"),
            QStringLiteral("Player"),
            QStringLiteral("group=%1 group-ack seq=%2 ok=%3 replies=%4 error=%5")
                .arg(config_.groupId)
                .arg(outcome.ack.seq)
                .arg(outcome.ack.ok ? 1 : 0)
                .arg(outcome.ack.replies.size())
                .arg(QString::fromStdString(outcome.ack.error)));
        emitGroupAck(outcome.ack);
    }
}

void RoomManager::handleStatusEvent(const spgs::control::PlayerStatusEvent& event)
{
    if (event.type == spgs::control::PlayerStatusEvent::Type::PrimaryOffline) {
        std::printf("[player-gs] group=%u PRIMARY_OFFLINE guid=%s policy=%s\n",
                    config_.groupId, event.alarm.guid.c_str(),
                    spgs::control::kPrimaryOfflinePolicyWait);
        std::fflush(stdout);
        if (!event.noticeJson.isEmpty()) {
            groupServer_.broadcast(
                spgs::control::PlayerCommandCodec::wrapJson(event.noticeJson));
        }
        ManagementLog::instance().append(
            QStringLiteral("ERROR"), QStringLiteral("Service"),
            QStringLiteral("group=%1 PRIMARY_OFFLINE guid=%2 policy=%3")
                .arg(config_.groupId)
                .arg(QString::fromStdString(event.alarm.guid))
                .arg(QString::fromLatin1(spgs::control::kPrimaryOfflinePolicyWait)));
        emitControlLine(spgs::control::encodeAlarm(event.alarm));
    } else if (event.type == spgs::control::PlayerStatusEvent::Type::PrimaryOnline) {
        std::string newPrimaryGuid;
        spgs::control::decodePrimaryOnline(event.noticeJson, nullptr, nullptr,
                                           &newPrimaryGuid, nullptr);
        if (!newPrimaryGuid.empty()) {
            deviceAddress_ = QStringLiteral("%1/%2")
                .arg(config_.groupId)
                .arg(QString::fromStdString(newPrimaryGuid))
                .toStdString();
        }
        std::printf("[player-gs] group=%u PRIMARY_ONLINE guid=%s "
                    "device-address=%s\n",
                    config_.groupId, newPrimaryGuid.c_str(),
                    deviceAddress_.c_str());
        std::fflush(stdout);
        if (!event.noticeJson.isEmpty()) {
            groupServer_.broadcast(
                spgs::control::PlayerCommandCodec::wrapJson(event.noticeJson));
        }
        ManagementLog::instance().append(
            QStringLiteral("INFO"), QStringLiteral("Service"),
            QStringLiteral("group=%1 PRIMARY_ONLINE guid=%2 device-address=%3")
                .arg(config_.groupId)
                .arg(QString::fromStdString(newPrimaryGuid))
                .arg(QString::fromStdString(deviceAddress_)));
    } else if (!event.alarm.code.empty()) {
        std::printf("[player-gs] group=%u ALARM code=%s guid=%s\n",
                    config_.groupId, event.alarm.code.c_str(),
                    event.alarm.guid.c_str());
        std::fflush(stdout);
        ManagementLog::instance().append(
            QString::fromStdString(event.alarm.severity) ==
                QStringLiteral("critical")
                ? QStringLiteral("ERROR") : QStringLiteral("WARN"),
            QStringLiteral("Service"),
            QStringLiteral("group=%1 ALARM code=%2 guid=%3 message=%4")
                .arg(config_.groupId)
                .arg(QString::fromStdString(event.alarm.code))
                .arg(QString::fromStdString(event.alarm.guid))
                .arg(QString::fromStdString(event.alarm.message)));
        emitControlLine(spgs::control::encodeAlarm(event.alarm));
    }
}

void RoomManager::onStatusTick()
{
    if (!statusMonitor_) {
        return;
    }
    const std::int64_t nowUs = static_cast<std::int64_t>(
        syncplayer::transport::steadyNowMonoUs());
    for (const auto& event : statusMonitor_->tick(nowUs)) {
        handleStatusEvent(event);
    }
}

void RoomManager::handleBusinessPayload(std::uint64_t clientId,
                                        const sc::Bytes& payload)
{
    if (sc::filetransfer::FileTransferCodec::isFileTransferMessage(payload)) {
        const std::string senderGuid = statusMonitor_
            ? statusMonitor_->guidForClientId(clientId) : std::string{};
        if (senderGuid.empty() || !fileTransfer_) {
            std::printf("[player-gs] group=%u file-frame dropped: unknown sender "
                        "clientId=%llu\n",
                        config_.groupId,
                        static_cast<unsigned long long>(clientId));
            std::fflush(stdout);
            return;
        }
        const std::string frame(payload.begin(), payload.end());
        std::string error;
        if (!fileTransfer_->handleFrame(senderGuid, frame, &error)) {
            std::printf("[player-gs] group=%u file-frame error peer=%s error=%s\n",
                        config_.groupId, senderGuid.c_str(), error.c_str());
            std::fflush(stdout);
        }
        return;
    }
    QByteArray json;
    std::string error;
    if (spgs::control::PlayerCommandCodec::unwrapJson(payload, &json, &error)) {
        const std::string kind = spgs::control::statusKindOf(json);
        if (kind == "fileserver.pull.progress") {
            handleFilePullProgress(json, clientId);
            return;
        }
        if (kind == spgs::control::kKindFrameOffer ||
            kind == spgs::control::kKindFrameChunk ||
            kind == spgs::control::kKindFrameClear) {
            std::string frameError;
            if (!frameRelay_->handlePayload(json, &frameError)) {
                std::printf("[player-gs] group=%u frame-error peer-client=%llu "
                            "error=%s\n",
                            config_.groupId,
                            static_cast<unsigned long long>(clientId),
                            frameError.c_str());
                std::fflush(stdout);
            }
            return;
        }
        if (kind == spgs::control::kKindStatusReport) {
            spgs::control::PlayerStatusSnapshot snapshot;
            if (spgs::control::decodeStatusReport(json, &snapshot) && statusMonitor_) {
                const std::int64_t nowUs = static_cast<std::int64_t>(
                    syncplayer::transport::steadyNowMonoUs());
                const auto result = statusMonitor_->onReport(clientId, snapshot, nowUs);
                if (!result.respJson.isEmpty()) {
                    groupServer_.sendTo(clientId,
                        spgs::control::PlayerCommandCodec::wrapJson(result.respJson));
                    bool accepted = true;
                    std::string rejectReason;
                    if (spgs::control::decodeStatusResp(
                            result.respJson, &accepted, nullptr, nullptr,
                            nullptr, nullptr, &rejectReason) &&
                        !accepted) {
                        std::printf("[player-gs] group=%u STATUS_REJECTED guid=%s "
                                    "reason=%s\n",
                                    config_.groupId, snapshot.guid.c_str(),
                                    rejectReason.c_str());
                        std::fflush(stdout);
                        ManagementLog::instance().append(
                            QStringLiteral("WARN"), QStringLiteral("Player"),
                            QStringLiteral("group=%1 STATUS_REJECTED guid=%2 reason=%3")
                                .arg(config_.groupId)
                                .arg(QString::fromStdString(snapshot.guid))
                                .arg(QString::fromStdString(rejectReason)));
                        spgs::control::PlayerAlarm alarm;
                        alarm.code = spgs::control::kAlarmReplicaLimit;
                        alarm.severity = QString::fromStdString(rejectReason)
                                                 .startsWith(QStringLiteral("replica limit"))
                                             ? "warning"
                                             : "error";
                        alarm.guid = snapshot.guid;
                        alarm.sinceUs = nowUs;
                        alarm.message = rejectReason;
                        emitControlLine(spgs::control::encodeAlarm(alarm));
                    }
                }
                for (const auto& event : result.events) {
                    handleStatusEvent(event);
                }
            }
            return;
        }
        if (kind == spgs::control::kKindStatusQuery) {
            emitControlLine(statusMonitor_->view(groupServer_.stats().memberCount,
                                                 groupServer_.stats().uplinkConnected)
                                .toJsonBytes());
            return;
        }
        spgs::control::PlayerCommand command;
        if (spgs::control::PlayerCommandCodec::decodeRequest(payload, &command, &error)) {
            handleCommand(json);
            return;
        }
        // player.command.event / player.command.ack and other BusinessPayloads.
        handleAck(payload);
        return;
    }
    // LightShowServer 的 SharePanel 自定义数据属性直接携带 player.command JSON，
    // 不经 BusinessPayload 封装；按同一命令入口处理。
    if (!payload.empty() && payload.front() == '{') {
        const QByteArray rawJson(reinterpret_cast<const char*>(payload.data()),
                                 static_cast<qsizetype>(payload.size()));
        handleCommand(rawJson);
        return;
    }
    handleAck(payload);
}

void RoomManager::notifyOffline(
    const std::function<void(bool, const std::string&)>& callback)
{
    if (groupServer_ && uplinkEnabled_) {
        groupServer_.notifyOffline(callback);
    } else if (callback) {
        callback(true, {});
    }
}

void RoomManager::close()
{
    setReady(false);
    if (localReplica_) {
        localReplica_->stop();
    }
    if (statusTimer_) {
        statusTimer_->stop();
        statusTimer_->deleteLater();
        statusTimer_ = nullptr;
    }
    if (controlServer_) {
        controlServer_->close();
        controlServer_->deleteLater();
        controlServer_ = nullptr;
    }
    for (QTcpSocket* socket : controlSockets_) {
        socket->disconnectFromHost();
        socket->deleteLater();
    }
    controlSockets_.clear();
    lineBuffers_.clear();
    ackSockets_.clear();
    if (groupServer_) {
        groupServer_.close();
    }
}

} // namespace spgs::control
