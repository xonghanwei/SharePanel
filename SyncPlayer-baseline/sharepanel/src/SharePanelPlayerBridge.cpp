// SyncPlayer <-> SharePanel AV management server bridge.
//
// Uses SharePanelClientSdk::makeGroupRecoverySession to log in to the access
// server (19600) and follow its dispatch to the AV management server room
// member plane (19604), then speaks the same BusinessPayload(Json) protocol as
// sharepanel-player: PlayerCommandEvent / PlayerCommandAck /
// player.status.report / player.frame.offer+chunk / fileserver.pull.*.
//
// Playback itself stays inside SyncPlayer: the UI receives PlaybackHandler and
// plays the resolved local material through PlayerRuntime::playLocalFile().
#include "sp_sharepanel/SharePanelPlayerBridge.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <cstdio>
#include <utility>

#include "SharePanel/File/FileTransferProtocol.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/SDK/SharePanelClientSdk.h"
#include "syncplayer/transport/MonoClock.h"

namespace sp_sharepanel {
namespace {

QString defaultMediaRoot(const std::string& guid)
{
    return QDir(QStandardPaths::writableLocation(
                    QStandardPaths::AppDataLocation))
        .filePath(QStringLiteral("player-media/") +
                  QString::fromStdString(guid));
}

bool isSafeRelativePath(const QString& value)
{
    if (value.isEmpty() || value.startsWith(QLatin1Char('/')) ||
        value.startsWith(QLatin1Char('\\')) || value.contains(QStringLiteral(".."))) {
        return false;
    }
    return true;
}

} // namespace

SharePanelPlayerBridge::SharePanelPlayerBridge(SharePanelPlayerBridgeOptions options)
    : options_(std::move(options))
{
    if (options_.guid.empty()) {
        options_.guid = options_.name;
    }
    if (options_.name.empty()) {
        options_.name = options_.guid;
    }
    if (options_.mediaRoot.empty()) {
        options_.mediaRoot = defaultMediaRoot(options_.guid).toStdString();
    }
}

SharePanelPlayerBridge::~SharePanelPlayerBridge()
{
    stop();
}

void SharePanelPlayerBridge::start()
{
    if (session_) {
        return;
    }

    const QString mediaRoot = QString::fromStdString(options_.mediaRoot);
    QDir().mkpath(mediaRoot);
    QDir().mkpath(QDir(mediaRoot).filePath(QStringLiteral("incoming")));

    if (options_.fileTransferEnabled) {
        sc::filetransfer::FileTransferOptions fileOptions;
        fileOptions.selfGuid = options_.guid;
        fileOptions.localRoot = mediaRoot.toStdString();
        fileOptions.outgoingRoot = mediaRoot.toStdString();
        fileOptions.incomingDirectory = "incoming";
        fileTransfer_ = std::make_unique<sc::filetransfer::FileTransferService>(
            fileOptions,
            [this](const std::string&, const sc::Bytes& frame) -> sc::sdk::Result {
                std::string error;
                if (!session_ || !session_->sendBytes(frame, &error)) {
                    return sc::sdk::Result(
                        sc::sdk::Status::SendFailed,
                        error.empty() ? "player group session is offline" : error);
                }
                return sc::sdk::Result{};
            });
        fileTransfer_->setEventHandler(
            [](const sc::filetransfer::FileTransferEvent& event) {
                std::printf("[sp-bridge] file-event type=%d peer=%s path=%s "
                            "bytes=%llu/%llu error=%s\n",
                            static_cast<int>(event.type), event.peerGuid.c_str(),
                            event.path.c_str(),
                            static_cast<unsigned long long>(event.transferredBytes),
                            static_cast<unsigned long long>(event.totalSize),
                            event.message.c_str());
                std::fflush(stdout);
            });
        fileServerPull_ = std::make_unique<spgs::player::FileServerPullClient>(
            options_.guid, mediaRoot.toStdString(),
            [](const std::string& line) {
                std::printf("%s\n", line.c_str());
                std::fflush(stdout);
            },
            [this](const spgs::player::FilePullProgress& progress) {
                sendFilePullProgress(progress);
            });
    }

    spgs::player::PlaybackFrameSourceOptions preview;
    preview.mode = spgs::player::PreviewMode::Video;
    preview.fps = std::max(1, options_.previewFps);
    preview.maxWidth = std::max(160, options_.previewWidth);
    preview.maxHeight = std::max(90, options_.previewHeight);
    preview.mediaRoot = options_.mediaRoot;
    preview.primaryOnly = !options_.previewAllPlayers;
    frameSource_ = std::make_unique<spgs::player::PlaybackFrameSource>(preview);

    sc::sdk::GroupRecoveryOptions recoveryOptions;
    recoveryOptions.centerHost = options_.centerHost;
    recoveryOptions.centerPort = options_.centerPort;
    recoveryOptions.account = options_.account;
    recoveryOptions.password = options_.password;
    recoveryOptions.guid = options_.guid;
    recoveryOptions.name = options_.name;
    recoveryOptions.reconnectDelayMs = options_.reconnectDelayMs;
    recoveryOptions.reportUnreachable = true;

    session_ = sc::sdk::SharePanelClientSdk::makeGroupRecoverySession(recoveryOptions);
    session_->setDataHandler([this](const sc::Bytes& wire) { onData(wire); });
    session_->setStateHandler([this](bool ready, const std::string& error) {
        onState(ready, error);
    });
    session_->start();

    QObject* context = QCoreApplication::instance();
    if (options_.statusReportIntervalMs > 0 && context) {
        statusTimer_ = new QTimer(context);
        QObject::connect(statusTimer_, &QTimer::timeout, context, [this]() {
            sendStatusReport();
        });
        statusTimer_->start(options_.statusReportIntervalMs);
    }
    if (options_.previewFps > 0 && context) {
        frameTimer_ = new QTimer(context);
        QObject::connect(frameTimer_, &QTimer::timeout, context, [this]() {
            std::string error;
            frameSource_->reportFrame(*this, state_, &error);
        });
        frameTimer_->start(std::max(100, 1000 / std::max(1, options_.previewFps)));
    }
}

void SharePanelPlayerBridge::stop()
{
    if (statusTimer_) {
        statusTimer_->stop();
        statusTimer_->deleteLater();
        statusTimer_ = nullptr;
    }
    if (frameTimer_) {
        frameTimer_->stop();
        frameTimer_->deleteLater();
        frameTimer_ = nullptr;
    }
    if (session_) {
        session_->stop();
        session_.reset();
    }
    fileTransfer_.reset();
    if (fileServerPull_) {
        fileServerPull_->close();
        fileServerPull_.reset();
    }
    frameSource_.reset();
}

void SharePanelPlayerBridge::setPlaybackHandler(PlaybackHandler handler)
{
    playbackHandler_ = std::move(handler);
}

void SharePanelPlayerBridge::setStateHandler(StateHandler handler)
{
    stateHandler_ = std::move(handler);
}

void SharePanelPlayerBridge::setPositionProvider(PositionProvider provider)
{
    positionProvider_ = std::move(provider);
}

void SharePanelPlayerBridge::setPlaybackPosition(std::int64_t positionUs, bool playing)
{
    state_.positionUs = positionUs;
    state_.playing = playing;
}

bool SharePanelPlayerBridge::ready() const
{
    return session_ && session_->ready();
}

bool SharePanelPlayerBridge::primary() const
{
    return session_ && session_->primary();
}

const std::string& SharePanelPlayerBridge::guid() const
{
    return options_.guid;
}

std::uint32_t SharePanelPlayerBridge::groupId() const
{
    return session_ ? session_->groupId() : 0;
}

bool SharePanelPlayerBridge::sendPayload(const sc::Bytes& wire, std::string* error)
{
    return session_ && session_->sendBytes(wire, error);
}

QString SharePanelPlayerBridge::resolveLocalMaterial(const QString& materialId,
                                                     const QString& category) const
{
    QString rel = materialId.trimmed();
    if (rel.isEmpty() || !isSafeRelativePath(rel)) {
        return {};
    }
    const QDir root(QString::fromStdString(options_.mediaRoot));
    QStringList candidates;
    if (!category.isEmpty() && isSafeRelativePath(category)) {
        candidates << root.filePath(category + QLatin1Char('/') + rel)
                   << root.filePath(QStringLiteral("incoming/") + category +
                                    QLatin1Char('/') + rel);
    }
    candidates << root.filePath(QStringLiteral("incoming/") + rel)
               << root.filePath(rel);
    for (const QString& candidate : candidates) {
        const QFileInfo info(candidate);
        if (info.exists() && info.isFile()) {
            return info.absoluteFilePath();
        }
    }

    // FileServer 下发时可能只给文件名，按名称在房间分类目录下查找一次。
    const QStringList searchRoots = category.isEmpty()
        ? QStringList{root.absolutePath()}
        : QStringList{root.filePath(category),
                      root.filePath(QStringLiteral("incoming/") + category)};
    for (const QString& searchRoot : searchRoots) {
        if (!QFileInfo(searchRoot).isDir()) {
            continue;
        }
        QDirIterator it(searchRoot, QStringList{rel}, QDir::Files,
                        QDirIterator::Subdirectories);
        if (it.hasNext()) {
            return it.next();
        }
    }
    return {};
}

void SharePanelPlayerBridge::onState(bool ready, const std::string& error)
{
    if (ready && session_) {
        state_.groupId = session_->groupId();
    }
    if (stateHandler_) {
        stateHandler_(ready, error);
    }
}

bool SharePanelPlayerBridge::sendStatusReport(std::string* error)
{
    if (!session_ || !session_->ready()) {
        if (error) {
            *error = "player session is not ready";
        }
        return false;
    }
    if (positionProvider_) {
        state_.positionUs = positionProvider_();
    }
    const auto status = session_->status();
    spgs::control::PlayerStatusSnapshot snapshot;
    snapshot.guid = options_.guid;
    snapshot.name = options_.name;
    snapshot.groupId = session_->groupId();
    snapshot.roomId = 1;
    snapshot.primary = session_->primary();
    snapshot.connState = "Ready";
    snapshot.failure =
        status.failure == sc::sdk::GroupServerFailure::Unresponsive
            ? "Unresponsive"
            : (status.failure == sc::sdk::GroupServerFailure::Unreachable
                   ? "Unreachable" : "None");
    snapshot.lastSeenUs = static_cast<std::int64_t>(
        syncplayer::transport::steadyNowMonoUs());
    snapshot.prepared = state_.prepared;
    snapshot.playing = state_.playing;
    snapshot.cardId = state_.cardId;
    snapshot.action = state_.action;
    snapshot.materialId = state_.params.value(QStringLiteral("materialId"))
                              .toString().toStdString();
    snapshot.lastError = state_.lastError;
    snapshot.epoch = state_.epoch;
    snapshot.playbackId = state_.playbackId;
    snapshot.controlRev = state_.controlRev;
    snapshot.hostSeq = state_.hostSeq;
    snapshot.positionUs = state_.positionUs;
    snapshot.startAtHostMonoUs = state_.startAtHostMonoUs;
    snapshot.avUnitId = state_.avUnitId;
    snapshot.avEvent = state_.avEvent;
    snapshot.avValue = state_.avValue;
    snapshot.appliedEvents = state_.appliedEvents;
    snapshot.rejectedEvents = state_.rejectedEvents;
    snapshot.waitingNewPrimary = state_.waitingNewPrimary;
    snapshot.frameSource = "video";
    snapshot.fps = static_cast<double>(options_.previewFps);
    const QByteArray json = spgs::control::encodeStatusReport(snapshot);
    return sendPayload(spgs::control::PlayerCommandCodec::wrapJson(json), error);
}

void SharePanelPlayerBridge::handleStatusMessage(const QByteArray& json)
{
    const std::string kind = spgs::control::statusKindOf(json);
    if (kind == spgs::control::kKindPrimaryOffline) {
        std::string offlineGuid, reason;
        spgs::control::decodePrimaryOffline(json, nullptr, nullptr,
                                            &offlineGuid, nullptr, &reason);
        state_.waitingNewPrimary = true;
        state_.primaryOfflineReason = reason.empty()
            ? std::string(spgs::control::kPrimaryOfflineMessage) : reason;
        state_.primaryGuid.clear();
        state_.prepared = false;
        state_.playing = false;
        return;
    }
    if (kind == spgs::control::kKindPrimaryOnline) {
        std::string newGuid;
        spgs::control::decodePrimaryOnline(json, nullptr, nullptr, &newGuid, nullptr);
        state_.waitingNewPrimary = false;
        state_.primaryOfflineReason.clear();
        state_.primaryGuid = newGuid;
        return;
    }
    if (kind == spgs::control::kKindStatusResp) {
        bool ok = false, primaryOnline = false, waiting = false;
        std::string primaryGuid;
        spgs::control::decodeStatusResp(json, &ok, nullptr, &primaryGuid,
                                        &primaryOnline, &waiting);
        if (!ok) {
            return;
        }
        state_.waitingNewPrimary = waiting;
        state_.primaryGuid = primaryGuid;
        if (waiting) {
            state_.primaryOfflineReason = spgs::control::kPrimaryOfflineMessage;
            state_.prepared = false;
            state_.playing = false;
        } else {
            state_.primaryOfflineReason.clear();
        }
    }
}

void SharePanelPlayerBridge::sendFilePullProgress(
    const spgs::player::FilePullProgress& progress)
{
    if (!session_ || !session_->ready()) {
        return;
    }
    QJsonObject report;
    report.insert(QStringLiteral("schemaVersion"), 1);
    report.insert(QStringLiteral("kind"), QStringLiteral("fileserver.pull.progress"));
    report.insert(QStringLiteral("groupId"), static_cast<qint64>(session_->groupId()));
    report.insert(QStringLiteral("roomId"), static_cast<qint64>(pullRoomId_));
    report.insert(QStringLiteral("guid"), QString::fromStdString(
        progress.guid.empty() ? options_.guid : progress.guid));
    report.insert(QStringLiteral("batchId"), QString::fromStdString(progress.batchId));
    report.insert(QStringLiteral("category"), QString::fromStdString(progress.category));
    report.insert(QStringLiteral("path"), QString::fromStdString(progress.path));
    report.insert(QStringLiteral("state"), QString::fromStdString(progress.state));
    report.insert(QStringLiteral("ratio"), progress.ratio);
    if (!progress.error.empty()) {
        report.insert(QStringLiteral("error"), QString::fromStdString(progress.error));
    }
    std::string sendError;
    sendPayload(spgs::control::PlayerCommandCodec::wrapJson(
                    QJsonDocument(report).toJson(QJsonDocument::Compact)),
                &sendError);
}

void SharePanelPlayerBridge::handleFileServerPull(const QByteArray& json)
{
    QJsonParseError parseError{};
    const QJsonObject object = QJsonDocument::fromJson(json, &parseError).object();
    pullRoomId_ = static_cast<std::uint32_t>(
        object.value(QStringLiteral("roomId")).toInt(0));
    QJsonObject ack;
    ack.insert(QStringLiteral("schemaVersion"), 1);
    ack.insert(QStringLiteral("kind"), QStringLiteral("fileserver.pull.resp"));
    ack.insert(QStringLiteral("groupId"), object.value(QStringLiteral("groupId")));
    ack.insert(QStringLiteral("roomId"), object.value(QStringLiteral("roomId")));
    ack.insert(QStringLiteral("batchId"), object.value(QStringLiteral("batchId")));
    ack.insert(QStringLiteral("guid"), QString::fromStdString(options_.guid));

    std::string error;
    bool ok = false;
    if (!fileServerPull_) {
        error = "player file transfer is disabled";
    } else {
        spgs::player::FileServerPullRequest request;
        request.batchId = object.value(QStringLiteral("batchId")).toString().toStdString();
        request.host = object.value(QStringLiteral("fileserverHost")).toString().toStdString();
        request.port = static_cast<std::uint16_t>(
            object.value(QStringLiteral("fileserverPort")).toInt(19605));
        request.fileserverGuid =
            object.value(QStringLiteral("fileserverGuid")).toString().toStdString();
        request.roomDir = object.value(QStringLiteral("roomDir")).toString().toStdString();
        const QJsonArray files = object.value(QStringLiteral("files")).toArray();
        for (const QJsonValue& value : files) {
            const QJsonObject item = value.toObject();
            spgs::player::FileServerPullItem entry;
            entry.category = item.value(QStringLiteral("category")).toString().toStdString();
            entry.path = item.value(QStringLiteral("path")).toString().toStdString();
            entry.size = static_cast<std::uint64_t>(
                item.value(QStringLiteral("size")).toDouble(0));
            request.files.push_back(std::move(entry));
        }
        ok = fileServerPull_->enqueue(request, &error);
    }
    ack.insert(QStringLiteral("ok"), ok);
    if (!ok) {
        ack.insert(QStringLiteral("error"), QString::fromStdString(error));
    }
    std::string sendError;
    sendPayload(spgs::control::PlayerCommandCodec::wrapJson(
                    QJsonDocument(ack).toJson(QJsonDocument::Compact)),
                &sendError);
    std::printf("[sp-bridge] fileserver-pull guid=%s ok=%d files=%d error=%s\n",
                options_.guid.c_str(), ok ? 1 : 0,
                object.value(QStringLiteral("files")).toArray().size(),
                error.empty() ? sendError.c_str() : error.c_str());
    std::fflush(stdout);
}

void SharePanelPlayerBridge::onData(const sc::Bytes& wire)
{
    if (fileTransfer_ &&
        sc::filetransfer::FileTransferCodec::isFileTransferMessage(wire)) {
        sc::GroupDataRouting routing;
        sc::Bytes ignoredBody;
        const bool decodedRouting =
            decodeGroupDataMessage(wire, &routing, &ignoredBody);
        const std::string senderGuid = routing.guid.empty()
            ? routing.senderGuid : routing.guid;
        std::string error;
        if (!decodedRouting || senderGuid.empty() ||
            !fileTransfer_->handleFrame(senderGuid, wire, &error)) {
            std::printf("[sp-bridge] file-frame error sender=%s kind=%s error=%s\n",
                        senderGuid.c_str(), routing.kind.c_str(),
                        error.empty() ? "invalid routing" : error.c_str());
            std::fflush(stdout);
        }
        return;
    }

    QByteArray json;
    std::string error;
    if (spgs::control::PlayerCommandCodec::unwrapJson(wire, &json, &error)) {
        const std::string kind = spgs::control::statusKindOf(json);
        if (kind == spgs::control::kKindPrimaryOffline ||
            kind == spgs::control::kKindPrimaryOnline ||
            kind == spgs::control::kKindStatusResp) {
            handleStatusMessage(json);
            return;
        }
        if (kind == "fileserver.pull.req") {
            handleFileServerPull(json);
            return;
        }
    }

    spgs::control::PlayerCommandEvent event;
    if (spgs::control::PlayerCommandCodec::decodeEvent(wire, &event, &error)) {
        applyEvent(event);
    }
}

void SharePanelPlayerBridge::applyEvent(
    const spgs::control::PlayerCommandEvent& event)
{
    if (state_.waitingNewPrimary) {
        ++state_.rejectedEvents;
        state_.lastError = spgs::control::kPrimaryOfflineMessage;
        sendAck(event.seq, event.cardId, false, state_.lastError);
        return;
    }
    if (session_ && event.groupId != 0 && session_->groupId() != 0 &&
        event.groupId != session_->groupId()) {
        ++state_.rejectedEvents;
        state_.lastError = "event groupId mismatch";
        sendAck(event.seq, event.cardId, false, state_.lastError);
        return;
    }
    if (primary() && !event.primaryGuid.empty() &&
        event.primaryGuid != options_.guid) {
        ++state_.rejectedEvents;
        state_.lastError = "event addresses a different primary player";
        sendAck(event.seq, event.cardId, false, state_.lastError);
        return;
    }
    if (event.controlRev <= state_.controlRev) {
        ++state_.rejectedEvents;
        state_.lastError = "stale or duplicate controlRev";
        sendAck(event.seq, event.cardId, false, state_.lastError);
        return;
    }

    state_.groupId = event.groupId;
    state_.primaryGuid = event.primaryGuid;
    state_.epoch = event.epoch;
    state_.playbackId = event.playbackId;
    state_.controlRev = event.controlRev;
    state_.hostSeq = event.hostSeq;
    state_.startAtHostMonoUs = event.startAtHostMonoUs;
    state_.localStartAtMonoUs = static_cast<std::int64_t>(
        syncplayer::transport::steadyNowMonoUs()) + 100000;
    state_.cardId = event.cardId;
    state_.action = event.action;
    for (auto it = event.params.constBegin(); it != event.params.constEnd(); ++it) {
        state_.params.insert(it.key(), it.value());
    }
    state_.lastError.clear();

    if (event.action == "load_media" || event.action == "prevnext") {
        state_.prepared = true;
        state_.playing = false;
    } else if (event.action == "play" || event.action == "seek") {
        state_.playing = true;
    } else if (event.action == "pause") {
        state_.playing = false;
    }
    ++state_.appliedEvents;

    if (playbackHandler_) {
        playbackHandler_(state_, event);
    }
    sendAck(event.seq, event.cardId, true, {});
}

void SharePanelPlayerBridge::sendAck(std::uint64_t seq,
                                     const std::string& cardId,
                                     bool ok,
                                     const std::string& error)
{
    spgs::control::PlayerCommandAck ack;
    ack.seq = seq;
    ack.cardId = cardId;
    ack.playerGuid = options_.guid;
    ack.ok = ok;
    ack.error = error;
    ack.appliedAtUs = static_cast<std::int64_t>(
        syncplayer::transport::steadyNowMonoUs());
    const sc::Bytes wire = spgs::control::PlayerCommandCodec::wrapJson(
        spgs::control::PlayerCommandCodec::encodeAck(ack));
    if (session_ && !wire.empty()) {
        std::string sendError;
        session_->sendBytes(wire, &sendError);
    }
}

} // namespace sp_sharepanel
