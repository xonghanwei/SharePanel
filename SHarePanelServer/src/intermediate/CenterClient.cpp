#include "SharePanel/Intermediate/CenterClient.h"

#include <algorithm>
#include <utility>
#include <vector>

#include <QAbstractSocket>
#include <QTimer>
#include <QTcpSocket>

#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Net/TcpControlChannel.h"

namespace sc::intermediate {
namespace {

constexpr int kTimeoutTickMs = 250;
constexpr std::uint64_t kAuthRequestId = 1;

quint32 readBe32(const char* data) {
    return (static_cast<quint32>(static_cast<unsigned char>(data[0])) << 24) |
           (static_cast<quint32>(static_cast<unsigned char>(data[1])) << 16) |
           (static_cast<quint32>(static_cast<unsigned char>(data[2])) << 8) |
           static_cast<quint32>(static_cast<unsigned char>(data[3]));
}

} // namespace

CenterClient::CenterClient(IntermediateUplinkConfig config,
                                         QObject* parent)
    : QObject(parent), config_(std::move(config)) {
    timeoutTimer_ = new QTimer(this);
    timeoutTimer_->setInterval(kTimeoutTickMs);
    connect(timeoutTimer_, &QTimer::timeout, this, [this]() { handleTimeout(); });

    reconnectTimer_ = new QTimer(this);
    reconnectTimer_->setSingleShot(true);
    connect(reconnectTimer_, &QTimer::timeout, this, [this]() { openSocket(); });
}

CenterClient::~CenterClient() {
    closed_ = true;
    if (reconnectTimer_) {
        reconnectTimer_->stop();
    }
    if (timeoutTimer_) {
        timeoutTimer_->stop();
    }
    if (socket_) {
        socket_->abort();
    }
    failAllPending("uplink client destroyed");
}

void CenterClient::start() {
    closed_ = false;
    timeoutTimer_->start();
    openSocket();
}

void CenterClient::close() {
    closed_ = true;
    if (reconnectTimer_) {
        reconnectTimer_->stop();
    }
    if (timeoutTimer_) {
        timeoutTimer_->stop();
    }
    if (socket_) {
        socket_->abort();
    }
    buffer_.clear();
    setConnectedState(false, "uplink closed");
    authenticated_ = false;
    failAllPending("uplink closed");
}

bool CenterClient::connected() const {
    return connected_ && authenticated_;
}

bool CenterClient::authenticated() const {
    return authenticated_;
}

std::size_t CenterClient::pendingCount() const {
    return pending_.size();
}

void CenterClient::setStateHandler(CenterStateHandler handler) {
    stateHandler_ = std::move(handler);
}

void CenterClient::setDeliverHandler(CenterDeliverHandler handler) {
    deliverHandler_ = std::move(handler);
}

void CenterClient::setGroupDataHandler(CenterGroupDataHandler handler) {
    groupDataHandler_ = std::move(handler);
}

void CenterClient::setCrossDeliverHandler(CenterCrossDeliverHandler handler) {
    crossDeliverHandler_ = std::move(handler);
}

void CenterClient::openSocket() {
    if (closed_) {
        return;
    }
    if (socket_) {
        socket_->disconnectFromHost();
        socket_->deleteLater();
        socket_ = nullptr;
    }
    buffer_.clear();

    auto* socket = new QTcpSocket(this);
    socket_ = socket;
    connect(socket, &QTcpSocket::connected, this, [this]() { handleConnected(); });
    connect(socket, &QTcpSocket::disconnected, this, [this]() { handleDisconnected(); });
    connect(socket, &QTcpSocket::readyRead, this, [this]() { handleReadyRead(); });
    connect(socket, &QTcpSocket::errorOccurred, this,
            [this](QAbstractSocket::SocketError) {
                if (!connected_ && !closed_) {
                    // The connection attempt itself failed.
                    buffer_.clear();
                    setConnectedState(false, "uplink connection failed");
                    scheduleReconnect();
                }
            });
    socket->connectToHost(QString::fromStdString(config_.host), config_.port);
}

void CenterClient::handleConnected() {
    connected_ = true;
    authenticated_ = false;
    sendAuth();
}

void CenterClient::handleDisconnected() {
    const bool wasConnected = connected_;
    connected_ = false;
    authenticated_ = false;
    buffer_.clear();
    if (wasConnected) {
        setConnectedState(false, "uplink connection lost");
    }
    failAllPending("uplink connection lost");
    scheduleReconnect();
}

void CenterClient::scheduleReconnect() {
    if (closed_ || authRejected_ || !config_.autoReconnect) {
        return;
    }
    if (reconnectTimer_->isActive()) {
        return;
    }
    ++stats_.reconnects;
    reconnectTimer_->start(std::max(100, config_.reconnectDelayMs));
}

void CenterClient::sendAuth() {
    QJsonObject request;
    request.insert(QStringLiteral("kind"), QStringLiteral("group.auth.req"));
    request.insert(QStringLiteral("requestId"),
                   static_cast<qint64>(kAuthRequestId));
    request.insert(QStringLiteral("account"),
                   QString::fromStdString(config_.account));
    request.insert(QStringLiteral("password"),
                   QString::fromStdString(config_.password));
    request.insert(QStringLiteral("guid"), QString::fromStdString(config_.guid));
    request.insert(QStringLiteral("name"), QString::fromStdString(config_.name));
    // Report the ingress address and dispatch token so the upper server can
    // hand clients everything they need to reconnect to this group server.
    if (!config_.authRole.empty()) {
        request.insert(QStringLiteral("role"),
                       QString::fromStdString(config_.authRole));
    }
    request.insert(QStringLiteral("clientHost"),
                   QString::fromStdString(config_.clientHost));
    request.insert(QStringLiteral("clientPort"),
                   static_cast<int>(config_.clientPort));
    request.insert(QStringLiteral("dispatchToken"),
                   QString::fromStdString(config_.dispatchToken));
    sendControl(request);
}

bool CenterClient::sendControl(const QJsonObject& value) {
    if (!socket_ || socket_->state() != QAbstractSocket::ConnectedState) {
        return false;
    }
    Bytes wire;
    if (!encodeGroupControl(value, &wire)) {
        return false;
    }
    socket_->write(TcpFrame::encode(bytesToQByteArray(wire)));
    socket_->flush();
    return true;
}

void CenterClient::handleReadyRead() {
    if (!socket_) {
        return;
    }
    buffer_.append(socket_->readAll());
    while (buffer_.size() >= 4) {
        const quint32 length = readBe32(buffer_.constData());
        if (length > 64u * 1024u * 1024u) {
            buffer_.clear();
            return;
        }
        if (buffer_.size() < static_cast<qsizetype>(4 + length)) {
            break;
        }
        const QByteArray payload = buffer_.mid(4, static_cast<qsizetype>(length));
        buffer_.remove(0, static_cast<qsizetype>(4 + length));

        const Bytes body = qByteArrayToBytes(payload);
        if (!isGroupControl(body)) {
            GroupDataRouting routing;
            Bytes dataBody;
            if (groupDataHandler_ &&
                decodeGroupDataMessage(body, &routing, &dataBody) &&
                routing.kind == kGroupDataDeliver &&
                routing.targetGuid == config_.guid) {
                groupDataHandler_(dataBody, routing.senderGuid);
            }
            continue;
        }
        QJsonObject value;
        if (!decodeGroupControl(body, &value)) {
            continue;
        }
        handleControl(value, body);
    }
}

void CenterClient::handleControl(const QJsonObject& value,
                                        const Bytes& wire) {
    const auto kind = value.value(QStringLiteral("kind")).toString();
    const auto requestId = static_cast<std::uint64_t>(
        value.value(QStringLiteral("requestId")).toVariant().toULongLong());

    if (kind == QLatin1String("group.auth.resp")) {
        const bool ok = value.value(QStringLiteral("ok")).toBool();
        if (!ok) {
            const auto error = value.value(QStringLiteral("error")).toString();
            authRejected_ = true;
            setConnectedState(false, error.toStdString());
            if (socket_) {
                socket_->abort();
            }
            return;
        }
        authenticated_ = true;
        setConnectedState(true, {});
        return;
    }

    if (kind == QLatin1String(kExchangePublishResponseKind)) {
        CenterPublishResult result;
        result.ok = value.value(QStringLiteral("ok")).toBool();
        result.messageId =
            value.value(QStringLiteral("messageId")).toString().toStdString();
        result.onlineTargets = static_cast<std::uint32_t>(
            value.value(QStringLiteral("onlineTargets")).toVariant().toUInt());
        result.delivered = static_cast<std::uint32_t>(
            value.value(QStringLiteral("delivered")).toVariant().toUInt());
        result.error = value.value(QStringLiteral("error")).toString().toStdString();
        completePending(requestId, result);
        return;
    }

    if (kind == QLatin1String(kExchangeDeliverKind)) {
        if (deliverHandler_) {
            deliverHandler_(wire);
        }
        return;
    }

    if (kind == QLatin1String(kCrossForwardResponseKind)) {
        CenterForwardResult result;
        result.ok = value.value(QStringLiteral("ok")).toBool();
        result.error = value.value(QStringLiteral("error")).toString().toStdString();
        result.messageId =
            value.value(QStringLiteral("messageId")).toString().toStdString();
        result.targetGroupId = static_cast<std::uint32_t>(
            value.value(QStringLiteral("targetGroupId")).toVariant().toUInt());
        completeCrossPending(requestId, result);
        return;
    }

    if (kind == QLatin1String(kCrossDeliverKind)) {
        if (crossDeliverHandler_) {
            crossDeliverHandler_(wire);
        }
        return;
    }

    if (kind == QLatin1String("group.server.offline.resp")) {
        const bool ok = value.value(QStringLiteral("ok")).toBool();
        const auto error =
            value.value(QStringLiteral("error")).toString().toStdString();
        completeOfflinePending(requestId, ok, error);
        return;
    }
}

void CenterClient::completePending(std::uint64_t requestId,
                                          const CenterPublishResult& result) {
    const auto it = pending_.find(requestId);
    if (it == pending_.end()) {
        return;
    }
    Pending pending = std::move(it->second);
    pending_.erase(it);
    if (result.ok) {
        ++stats_.completed;
    } else {
        ++stats_.failed;
    }
    if (pending.handler) {
        pending.handler(requestId, result);
    }
}

void CenterClient::completeCrossPending(
    std::uint64_t requestId, const CenterForwardResult& result) {
    const auto it = crossPending_.find(requestId);
    if (it == crossPending_.end()) {
        return;
    }
    CrossPending pending = std::move(it->second);
    crossPending_.erase(it);
    if (result.ok) {
        ++stats_.completed;
    } else {
        ++stats_.failed;
    }
    if (pending.handler) {
        pending.handler(requestId, result);
    }
}

void CenterClient::completeOfflinePending(std::uint64_t requestId,
                                          bool ok,
                                          const std::string& error) {
    const auto it = offlinePending_.find(requestId);
    if (it == offlinePending_.end()) {
        return;
    }
    OfflinePending pending = std::move(it->second);
    offlinePending_.erase(it);
    if (pending.handler) {
        pending.handler(ok, error);
    }
}

void CenterClient::failAllPending(const std::string& error) {
    if (!pending_.empty()) {
        auto pending = std::move(pending_);
        pending_.clear();
        for (auto& entry : pending) {
            ++stats_.failed;
            if (!entry.second.handler) {
                continue;
            }
            CenterPublishResult result;
            result.ok = false;
            result.error = error;
            entry.second.handler(entry.first, result);
        }
    }
    if (!crossPending_.empty()) {
        auto cross = std::move(crossPending_);
        crossPending_.clear();
        for (auto& entry : cross) {
            ++stats_.failed;
            if (!entry.second.handler) {
                continue;
            }
            CenterForwardResult result;
            result.ok = false;
            result.error = error;
            entry.second.handler(entry.first, result);
        }
    }
    if (!offlinePending_.empty()) {
        auto offline = std::move(offlinePending_);
        offlinePending_.clear();
        for (auto& entry : offline) {
            if (entry.second.handler) {
                entry.second.handler(false, error);
            }
        }
    }
}

void CenterClient::handleTimeout() {
    const auto now = Clock::now();
    std::vector<std::uint64_t> expired;
    for (const auto& entry : pending_) {
        if (entry.second.deadline <= now) {
            expired.push_back(entry.first);
        }
    }
    for (const auto requestId : expired) {
        CenterPublishResult result;
        result.ok = false;
        result.error = "uplink response timeout";
        completePending(requestId, result);
    }

    std::vector<std::uint64_t> crossExpired;
    for (const auto& entry : crossPending_) {
        if (entry.second.deadline <= now) {
            crossExpired.push_back(entry.first);
        }
    }
    for (const auto requestId : crossExpired) {
        CenterForwardResult result;
        result.ok = false;
        result.error = "uplink response timeout";
        completeCrossPending(requestId, result);
    }

    std::vector<std::uint64_t> offlineExpired;
    for (const auto& entry : offlinePending_) {
        if (entry.second.deadline <= now) {
            offlineExpired.push_back(entry.first);
        }
    }
    for (const auto requestId : offlineExpired) {
        completeOfflinePending(requestId, false, "uplink response timeout");
    }
}

void CenterClient::publish(const std::string& exchangeId,
                                  const std::string& payloadType,
                                  const std::string& selector,
                                  const Bytes& payload,
                                  std::uint32_t sourceGroupId,
                                  std::uint32_t targetGroupId,
                                  std::uint64_t requestId,
                                  CenterPublishHandler handler) {
    if (!connected()) {
        ++stats_.rejected;
        if (handler) {
            CenterPublishResult result;
            result.ok = false;
            result.error = "uplink center is not connected";
            handler(requestId, result);
        }
        return;
    }
    if (pending_.size() >= config_.maxPendingRequests) {
        ++stats_.rejected;
        if (handler) {
            CenterPublishResult result;
            result.ok = false;
            result.error = "uplink queue is full";
            handler(requestId, result);
        }
        return;
    }

    QJsonObject request;
    request.insert(QStringLiteral("kind"),
                   QString::fromLatin1(kExchangePublishRequestKind));
    request.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
    request.insert(QStringLiteral("guid"), QString::fromStdString(config_.guid));
    request.insert(QStringLiteral("exchange"), QString::fromStdString(exchangeId));
    request.insert(QStringLiteral("payloadType"),
                   QString::fromStdString(payloadType));
    request.insert(QStringLiteral("selector"), QString::fromStdString(selector));
    request.insert(QStringLiteral("sourceGroupId"),
                   static_cast<int>(sourceGroupId));
    request.insert(QStringLiteral("targetGroupId"),
                   static_cast<int>(targetGroupId));
    request.insert(QStringLiteral("payload"),
                   QString::fromLatin1(bytesToQByteArray(payload).toBase64()));

    if (!sendControl(request)) {
        ++stats_.rejected;
        if (handler) {
            CenterPublishResult result;
            result.ok = false;
            result.error = "uplink center is not connected";
            handler(requestId, result);
        }
        return;
    }

    Pending pending;
    pending.handler = std::move(handler);
    pending.deadline = Clock::now() +
                       std::chrono::milliseconds(
                           std::max(1, config_.responseTimeoutMs));
    pending_.emplace(requestId, std::move(pending));
    ++stats_.published;
}

void CenterClient::forwardCrossGroup(const std::string& senderGuid,
                                     const std::string& targetGuid,
                                     const std::string& messageKind,
                                     const Bytes& originalFrame,
                                     std::uint64_t requestId,
                                     CenterForwardHandler handler) {
    if (!connected()) {
        ++stats_.rejected;
        if (handler) {
            CenterForwardResult result;
            result.ok = false;
            result.error = "uplink center is not connected";
            handler(requestId, result);
        }
        return;
    }

    CrossGroupEnvelope envelope;
    envelope.requestId = requestId;
    envelope.sourceGroupId = config_.sourceGroupId;
    // The source group server does not know the target group: leave it to
    // the upper server, which resolves it from the database.
    envelope.targetGroupId = 0;
    // The member identity comes from the source server's session, never from
    // the client frame.
    envelope.senderGuid = senderGuid;
    envelope.senderName = config_.name;
    envelope.targetGuid = targetGuid;
    envelope.messageKind = messageKind;
    envelope.originalFrame = originalFrame;

    QJsonObject frame = encodeCrossGroupEnvelope(envelope);
    frame.insert(QStringLiteral("kind"),
                 QString::fromLatin1(kCrossForwardRequestKind));
    if (!sendControl(frame)) {
        ++stats_.rejected;
        if (handler) {
            CenterForwardResult result;
            result.ok = false;
            result.error = "uplink center is not connected";
            handler(requestId, result);
        }
        return;
    }

    CrossPending pending;
    pending.handler = std::move(handler);
    pending.deadline = Clock::now() +
                       std::chrono::milliseconds(
                           std::max(1, config_.responseTimeoutMs));
    crossPending_.emplace(requestId, std::move(pending));
    ++stats_.published;
}

void CenterClient::notifyOffline(CenterOfflineHandler handler) {
    if (!connected()) {
        if (handler) {
            handler(false, "uplink center is not connected");
        }
        return;
    }

    const auto requestId = nextOfflineRequestId_++;
    QJsonObject request;
    request.insert(QStringLiteral("kind"),
                   QStringLiteral("group.server.offline"));
    request.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
    request.insert(QStringLiteral("guid"), QString::fromStdString(config_.guid));

    if (!sendControl(request)) {
        if (handler) {
            handler(false, "uplink center is not connected");
        }
        return;
    }

    OfflinePending pending;
    pending.handler = std::move(handler);
    pending.deadline = Clock::now() +
                       std::chrono::milliseconds(
                           std::max(1, config_.responseTimeoutMs));
    offlinePending_.emplace(requestId, std::move(pending));
}

void CenterClient::setConnectedState(bool connected,
                                            const std::string& error) {
    stats_.connected = connected;
    stats_.authenticated = connected && authenticated_;
    if (stateHandler_) {
        stateHandler_(connected, error);
    }
}

CenterClient::Stats CenterClient::stats() const {
    Stats out = stats_;
    out.pending = pending_.size();
    out.connected = connected_ && authenticated_;
    out.authenticated = authenticated_;
    return out;
}

} // namespace sc::intermediate
