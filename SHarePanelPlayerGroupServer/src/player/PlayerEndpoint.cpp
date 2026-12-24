#include "player/PlayerEndpoint.h"

#include <QCoreApplication>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QTimer>

#include <cstdio>
#include <utility>

#include "SharePanel/File/FileTransferProtocol.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/SDK/SharePanelClientSdk.h"
#include "syncplayer/transport/MonoClock.h"

namespace spgs::player {

PlayerEndpoint::PlayerEndpoint(PlayerEndpointOptions options)
    : options_(std::move(options))
{
    recoveryOptions_.centerHost = options_.centerHost;
    recoveryOptions_.centerPort = options_.centerPort;
    recoveryOptions_.account = options_.account;
    recoveryOptions_.password = options_.password;
    recoveryOptions_.guid = options_.guid;
    recoveryOptions_.name = options_.name;
    recoveryOptions_.connectTimeoutMs = options_.connectTimeoutMs;
    recoveryOptions_.authTimeoutMs = options_.authTimeoutMs;
    recoveryOptions_.reconnectDelayMs = options_.reconnectDelayMs;
    recoveryOptions_.heartbeatIntervalMs = options_.heartbeatIntervalMs;
    recoveryOptions_.heartbeatTimeoutMs = options_.heartbeatTimeoutMs;
    recoveryOptions_.reconnectDelayMs = options_.reconnectDelayMs;
    recoveryOptions_.reportUnreachable = options_.reportUnreachable;
}

PlayerEndpoint::~PlayerEndpoint()
{
    stop();
}

void PlayerEndpoint::start()
{
    if (session_) {
        return;
    }
    if (options_.fileTransferEnabled) {
        QString mediaRoot = QString::fromStdString(options_.mediaRoot);
        if (mediaRoot.isEmpty()) {
            mediaRoot = QDir(QStandardPaths::writableLocation(
                                 QStandardPaths::AppDataLocation))
                            .filePath(QStringLiteral("player-media/") +
                                      QString::fromStdString(options_.guid));
        }
        QDir().mkpath(mediaRoot);
        QDir().mkpath(QDir(mediaRoot).filePath(QStringLiteral("incoming")));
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
            [this](const sc::filetransfer::FileTransferEvent& event) {
                std::printf("[player] file-event guid=%s type=%d peer=%s path=%s "
                            "bytes=%llu/%llu error=%s\n",
                            options_.guid.c_str(),
                            static_cast<int>(event.type),
                            event.peerGuid.c_str(), event.path.c_str(),
                            static_cast<unsigned long long>(event.transferredBytes),
                            static_cast<unsigned long long>(event.totalSize),
                            event.message.c_str());
                std::fflush(stdout);
            });
        fileServerPull_ = std::make_unique<FileServerPullClient>(
            options_.guid, mediaRoot.toStdString(),
            [](const std::string& line) {
                std::printf("%s\n", line.c_str());
                std::fflush(stdout);
            },
            [this](const FilePullProgress& progress) {
                sendFilePullProgress(progress);
            });
    }
    session_ = sc::sdk::SharePanelClientSdk::makeGroupRecoverySession(recoveryOptions_);
    session_->setDataHandler([this](const sc::Bytes& wire) { onData(wire); });
    session_->setStateHandler([this](bool ready, const std::string& error) {
        onState(ready, error);
    });
    session_->start();
    if (options_.statusReportIntervalMs > 0) {
        statusTimer_ = new QTimer(QCoreApplication::instance());
        QObject::connect(statusTimer_, &QTimer::timeout,
                         QCoreApplication::instance(), [this]() {
                             sendStatusReport();
                         });
        statusTimer_->start(options_.statusReportIntervalMs);
    }
}

void PlayerEndpoint::stop()
{
    if (statusTimer_) {
        statusTimer_->stop();
        statusTimer_->deleteLater();
        statusTimer_ = nullptr;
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
}

bool PlayerEndpoint::ready() const
{
    return session_ && session_->ready();
}

bool PlayerEndpoint::primary() const
{
    return session_ && session_->primary();
}

std::uint32_t PlayerEndpoint::groupId() const
{
    return session_ ? session_->groupId() : 0;
}

sc::sdk::DispatchInfo PlayerEndpoint::dispatchInfo() const
{
    return session_ ? session_->dispatchInfo() : sc::sdk::DispatchInfo{};
}

sc::sdk::GroupConnectionStatus PlayerEndpoint::connectionStatus() const
{
    return session_ ? session_->status() : sc::sdk::GroupConnectionStatus{};
}

void PlayerEndpoint::setEventHandler(EventHandler handler)
{
    eventHandler_ = std::move(handler);
}

void PlayerEndpoint::setStateHandler(StateHandler handler)
{
    stateHandler_ = std::move(handler);
}

void PlayerEndpoint::setPrimaryStateHandler(PrimaryStateHandler handler)
{
    primaryStateHandler_ = std::move(handler);
}

bool PlayerEndpoint::sendPayload(const sc::Bytes& wire, std::string* error)
{
    return session_ && session_->sendBytes(wire, error);
}

bool PlayerEndpoint::sendCommand(const spgs::control::PlayerCommand& command,
                                 std::string* error)
{
    const sc::Bytes wire = spgs::control::PlayerCommandCodec::wrapJson(
        spgs::control::PlayerCommandCodec::encodeRequest(command));
    if (wire.empty()) {
        if (error) {
            *error = "failed to encode player command payload";
        }
        return false;
    }
    return sendPayload(wire, error);
}

void PlayerEndpoint::onState(bool ready, const std::string& error)
{
    if (ready && session_) {
        state_.groupId = session_->groupId();
    }
    if (stateHandler_) {
        stateHandler_(ready, error);
    }
}

bool PlayerEndpoint::sendStatusReport(std::string* error)
{
    if (!session_ || !session_->ready()) {
        if (error) {
            *error = "player session is not ready";
        }
        return false;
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
    snapshot.startAtHostMonoUs = state_.startAtHostMonoUs;
    snapshot.avUnitId = state_.avUnitId;
    snapshot.avEvent = state_.avEvent;
    snapshot.avValue = state_.avValue;
    snapshot.appliedEvents = state_.appliedEvents;
    snapshot.rejectedEvents = state_.rejectedEvents;
    snapshot.waitingNewPrimary = state_.waitingNewPrimary;
    const QByteArray json = spgs::control::encodeStatusReport(snapshot);
    return sendPayload(spgs::control::PlayerCommandCodec::wrapJson(json), error);
}

void PlayerEndpoint::notifyPrimaryState(const std::string& reason)
{
    if (primaryStateHandler_) {
        primaryStateHandler_(state_.waitingNewPrimary,
                             state_.primaryOfflineReason,
                             state_.primaryGuid);
    }
    std::printf("[player] PRIMARY_STATE guid=%s waiting=%d primary=%s reason=%s\n",
                options_.guid.c_str(), state_.waitingNewPrimary ? 1 : 0,
                state_.primaryGuid.c_str(), reason.c_str());
    std::fflush(stdout);
}

void PlayerEndpoint::handleStatusMessage(const QByteArray& json)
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
        notifyPrimaryState(state_.primaryOfflineReason);
        return;
    }
    if (kind == spgs::control::kKindPrimaryOnline) {
        std::string newGuid;
        spgs::control::decodePrimaryOnline(json, nullptr, nullptr, &newGuid, nullptr);
        state_.waitingNewPrimary = false;
        state_.primaryOfflineReason.clear();
        state_.primaryGuid = newGuid;
        notifyPrimaryState({});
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
        const bool changed = state_.waitingNewPrimary != waiting;
        state_.waitingNewPrimary = waiting;
        state_.primaryGuid = primaryGuid;
        if (waiting) {
            state_.primaryOfflineReason = spgs::control::kPrimaryOfflineMessage;
            state_.prepared = false;
            state_.playing = false;
        } else {
            state_.primaryOfflineReason.clear();
        }
        if (changed) {
            notifyPrimaryState(state_.primaryOfflineReason);
        }
    }
}

void PlayerEndpoint::sendFilePullProgress(const FilePullProgress& progress)
{
    if (!session_ || !session_->ready())
        return;
    QJsonObject report;
    report.insert(QStringLiteral("schemaVersion"), 1);
    report.insert(QStringLiteral("kind"), QStringLiteral("fileserver.pull.progress"));
    report.insert(QStringLiteral("groupId"), static_cast<qint64>(session_->groupId()));
    report.insert(QStringLiteral("roomId"), static_cast<qint64>(pullRoomId_));
    report.insert(QStringLiteral("guid"), QString::fromStdString(progress.guid.empty()
                                                                    ? options_.guid
                                                                    : progress.guid));
    report.insert(QStringLiteral("batchId"), QString::fromStdString(progress.batchId));
    report.insert(QStringLiteral("category"), QString::fromStdString(progress.category));
    report.insert(QStringLiteral("path"), QString::fromStdString(progress.path));
    report.insert(QStringLiteral("state"), QString::fromStdString(progress.state));
    report.insert(QStringLiteral("ratio"), progress.ratio);
    if (!progress.error.empty())
        report.insert(QStringLiteral("error"), QString::fromStdString(progress.error));
    std::string sendError;
    session_->sendBytes(spgs::control::PlayerCommandCodec::wrapJson(
                            QJsonDocument(report).toJson(QJsonDocument::Compact)),
                        &sendError);
}

void PlayerEndpoint::handleFileServerPull(const QByteArray& json)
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
        FileServerPullRequest request;
        request.batchId = object.value(QStringLiteral("batchId")).toString().toStdString();
        request.host = object.value(QStringLiteral("fileserverHost")).toString().toStdString();
        request.port = static_cast<std::uint16_t>(
            object.value(QStringLiteral("fileserverPort")).toInt(19605));
        request.fileserverGuid =
            object.value(QStringLiteral("fileserverGuid")).toString().toStdString();
        request.roomDir = object.value(QStringLiteral("roomDir")).toString().toStdString();
        for (const QJsonValue& value : object.value(QStringLiteral("files")).toArray()) {
            const QJsonObject item = value.toObject();
            FileServerPullItem entry;
            entry.category = item.value(QStringLiteral("category")).toString().toStdString();
            entry.path = item.value(QStringLiteral("path")).toString().toStdString();
            entry.size = static_cast<std::uint64_t>(
                item.value(QStringLiteral("size")).toDouble(0));
            request.files.push_back(std::move(entry));
        }
        ok = fileServerPull_->enqueue(request, &error);
    }
    ack.insert(QStringLiteral("ok"), ok);
    if (!ok)
        ack.insert(QStringLiteral("error"), QString::fromStdString(error));
    std::string sendError;
    sendPayload(spgs::control::PlayerCommandCodec::wrapJson(
                    QJsonDocument(ack).toJson(QJsonDocument::Compact)),
                &sendError);
    std::printf("[player] fileserver-pull guid=%s ok=%d files=%lld error=%s\n",
                options_.guid.c_str(), ok ? 1 : 0,
                static_cast<long long>(object.value(QStringLiteral("files")).toArray().size()),
                error.empty() ? sendError.c_str() : error.c_str());
    std::fflush(stdout);
}

void PlayerEndpoint::onData(const sc::Bytes& wire)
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
            std::printf("[player] file-frame error guid=%s sender=%s kind=%s "
                        "target=%s error=%s\n",
                        options_.guid.c_str(), senderGuid.c_str(),
                        routing.kind.c_str(), routing.targetGuid.c_str(),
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
        return;
    }
    // 共享 AvEventCodec 解码：兼容 LightShowServer 直接编码的 Modbus 帧与 JSON 负荷。
    const auto av = sc::codec::AvEventCodec{}.decode(
        sc::codec::AvCodecProtocol::Auto, wire);
    if (av.ok()) {
        applyAvEvent(av.value);
    }
    // 其他帧属于 SDK 分组控制 / 心跳协议，忽略。
}

void PlayerEndpoint::applyAvEvent(const sc::codec::AvCodecDecodedEvent& decoded)
{
    spgs::control::PlayerCommandEvent event;
    event.seq = ++directSeq_;
    event.groupId = session_ ? session_->groupId() : 0;
    event.cardId = decoded.cardId ? decoded.cardId : "";
    event.action = decoded.apiName ? decoded.apiName : "";
    event.controlRev = state_.controlRev + 1;
    event.params.insert(QStringLiteral("event"), decoded.event);
    event.params.insert(QStringLiteral("value"), decoded.value);
    event.params.insert(QStringLiteral("unitId"), decoded.unitId);
    applyEvent(event);
}

void PlayerEndpoint::applyEvent(const spgs::control::PlayerCommandEvent& event)
{
    // Decided policy: while the primary is offline, replicas hold and wait for
    // a new primary; they never promote themselves or execute old events.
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
    // Calibrate playback start on the local steady clock so hosts with
    // different monotonic epochs still seek to the same media position.
    state_.localStartAtMonoUs =
        static_cast<std::int64_t>(syncplayer::transport::steadyNowMonoUs()) +
        100000;
    state_.cardId = event.cardId;
    state_.action = event.action;
    for (auto it = event.params.constBegin(); it != event.params.constEnd(); ++it) {
        state_.params.insert(it.key(), it.value());
    }
    state_.lastError.clear();

    const QByteArray eventJson = spgs::control::PlayerCommandCodec::encodeEvent(event);
    const sc::Bytes avWire(eventJson.constBegin(), eventJson.constEnd());
    const auto av = sc::codec::AvEventCodec{}.decodeCommand(avWire);
    if (av.ok()) {
        state_.avUnitId = av.value.unitId;
        state_.avEvent = av.value.event;
        state_.avValue = av.value.value;
        state_.avAction = av.value.action;
        state_.avApiName = av.value.apiName ? av.value.apiName : "";
        const int expectedUnit = options_.expectedUnitId > 0
            ? options_.expectedUnitId
            : (options_.expectedUnitId == 0
                   ? 0
                   : static_cast<int>(sc::codec::avCodecUnitIdFromGroupId(
                         state_.groupId, options_.groupIdBase)));
        if (expectedUnit > 0 && state_.avUnitId != 0 &&
            state_.avUnitId != expectedUnit) {
            ++state_.rejectedEvents;
            state_.lastError = "unitId does not match this group device address";
            sendAck(event.seq, event.cardId, false, state_.lastError);
            return;
        }
    } else {
        state_.avUnitId = 0;
        state_.avEvent = 0;
        state_.avValue = 0;
        state_.avAction = 0;
        state_.avApiName.clear();
    }

    if (event.action == "load_media" || event.action == "prevnext") {
        state_.prepared = true;
        state_.playing = false;
    } else if (event.action == "play") {
        state_.playing = true;
    } else if (event.action == "pause") {
        state_.playing = false;
    } else if (event.action == "seek") {
        state_.playing = true;
    }
    ++state_.appliedEvents;

    if (eventHandler_) {
        eventHandler_(state_, event);
    }
    sendAck(event.seq, event.cardId, true, {});
}

void PlayerEndpoint::sendAck(std::uint64_t seq,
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

} // namespace spgs::player
