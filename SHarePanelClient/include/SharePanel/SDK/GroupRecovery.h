#pragma once

#include <chrono>
#include <cstdint>
#include <algorithm>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include <QHostAddress>
#include <QJsonObject>
#include <QObject>
#include <QTcpSocket>
#include <QTimer>

#include "SharePanel/Core/Types.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Net/TcpControlChannel.h"

namespace sc::sdk {

// Dispatch information the upper server sends back with group.auth.resp:
// the group server the client must connect to and the dispatch token to join.
struct DispatchInfo {
    std::string host;
    std::uint16_t port = 0;
    std::string dispatchToken;
    // The group the member belongs to. The member reports it back when it
    // tells the upper server that the group server cannot be used: the
    // instance may be gone by then, so the group cannot be looked up in the
    // registry of the upper server any more.
    std::uint32_t groupId = 0;
};

inline bool parseDispatchInfo(const Bytes& wire, DispatchInfo* out) {
    if (!out || !isGroupControl(wire)) {
        return false;
    }
    QJsonObject value;
    if (!decodeGroupControl(wire, &value) ||
        value.value(QStringLiteral("kind")).toString() !=
            QLatin1String("group.auth.resp") ||
        !value.value(QStringLiteral("ok")).toBool()) {
        return false;
    }
    DispatchInfo info;
    info.host =
        value.value(QStringLiteral("groupServerHost")).toString().toStdString();
    info.port = static_cast<std::uint16_t>(
        value.value(QStringLiteral("groupServerPort")).toVariant().toUInt());
    info.dispatchToken =
        value.value(QStringLiteral("dispatchToken")).toString().toStdString();
    info.groupId = static_cast<std::uint32_t>(
        value.value(QStringLiteral("groupId")).toVariant().toUInt());
    if (info.host.empty() || info.port == 0) {
        return false;
    }
    *out = std::move(info);
    return true;
}

// Why the group server cannot be used.
//
// The two reasons need different handling: a server that is not reachable is
// usually down, while a server that accepts the connection but does not
// answer is stuck. The stuck case is the one that the exit code of the
// process never reports, so the client has to notice it.
enum class GroupServerFailure {
    None = 0,
    // The connection could not be established: nothing is listening or the
    // network does not carry the connection.
    Unreachable,
    // The connection is up but the group server does not answer: it is stuck.
    Unresponsive,
};

enum class GroupConnectionState {
    Idle = 0,
    // The upper server is asked for the dispatch information.
    Authenticating,
    // The connection to the group server is being established.
    Connecting,
    // The connection is up and the member handshake is running.
    Joining,
    // The group server is reachable and the member is joined.
    Ready,
    // The group server cannot be used at the moment.
    Degraded,
    Stopped,
};

// The state of the connection to the group server.
struct GroupConnectionStatus {
    GroupConnectionState state = GroupConnectionState::Idle;
    GroupServerFailure failure = GroupServerFailure::None;
    // The last error, empty when there was none.
    std::string error;
    // Number of consecutive failures of the group server.
    int consecutiveFailures = 0;
    // Milliseconds since the epoch of the last state change.
    std::uint64_t lastTransitionMs = 0;
    // The group server the client is talking to or was talking to.
    std::string groupServerHost;
    std::uint16_t groupServerPort = 0;
    // The delay of the last scheduled reconnect; it grows with every failure.
    int lastReconnectDelayMs = 0;
    // The number of reconnects since the session started.
    int reconnectAttempts = 0;
};

struct GroupRecoveryOptions {
    std::string centerHost = "127.0.0.1";
    std::uint16_t centerPort = 19020;
    std::string account;
    std::string password;
    std::string guid;
    std::string name;
    int connectTimeoutMs = 3000;
    int reconnectDelayMs = 1000;
    int authTimeoutMs = 3000;

    // The client confirms with the group server that it is still serving. The
    // answer arrives inside the event loop of the group server, so a group
    // server that is stuck stops answering and the client notices it. Zero
    // turns the heartbeat off.
    //
    // At most one heartbeat is open at a time: the next one is sent after the
    // answer of the previous one arrived. A group server that does not answer
    // any more is therefore noticed after one timeout, no matter how short
    // the interval is.
    int heartbeatIntervalMs = 3000;
    // How long the answer of the heartbeat may take. After that the group
    // server counts as stuck. The timeout is measured from the heartbeat that
    // was sent.
    int heartbeatTimeoutMs = 2000;
    // The suffix the group server appends to the answer of a heartbeat.
    std::string heartbeatReplySuffix = "!!";

    // The reconnect delay grows exponentially and is spread with a jitter, so
    // that the members of a group that all lost the server do not come back at
    // the same moment.
    int reconnectBaseDelayMs = 500;
    int reconnectMaxDelayMs = 8000;
    int reconnectJitterMs = 300;

    // The number of consecutive failures after which the session stops trying
    // and reports the failure. Zero keeps trying.
    int maxConsecutiveFailures = 0;

    // Report a group server that cannot be used to the upper server, so that
    // it stops dispatching new members to it.
    bool reportUnreachable = true;
};

// Owns the two connections a client needs: the upper server (authentication
// and dispatch information) and the group server of its group (member
// traffic). When the group server dies or restarts, the member connection is
// automatically rebuilt from the dispatch information, so the client returns
// to a usable state without application intervention.
//
// Messages are sent exactly as before (group.send.req / group.data.req): the
// client never carries a group id. While the group server is unavailable,
// send() fails immediately with a clear error so the application can retry.
class GroupRecoverySession final : public QObject {
public:
    using DataHandler = std::function<void(const Bytes& wire)>;
    using StateHandler =
        std::function<void(bool ready, const std::string& error)>;
    using SendResultHandler =
        std::function<void(bool ok, const std::string& error)>;
    // Reports the state of the connection to the group server.
    using StatusHandler =
        std::function<void(const GroupConnectionStatus& status)>;

    explicit GroupRecoverySession(GroupRecoveryOptions options,
                                  QObject* parent = nullptr)
        : QObject(parent), options_(std::move(options)) {
        center_ = new QTcpSocket(this);
        group_ = new QTcpSocket(this);
        reconnectTimer_ = new QTimer(this);
        reconnectTimer_->setSingleShot(true);
        authTimer_ = new QTimer(this);
        authTimer_->setSingleShot(true);
        heartbeatTimer_ = new QTimer(this);
        heartbeatTimer_->setInterval(std::max(200, options_.heartbeatIntervalMs));
        heartbeatTimeoutTimer_ = new QTimer(this);
        heartbeatTimeoutTimer_->setSingleShot(true);

        QObject::connect(center_, &QTcpSocket::connected, this,
                         [this]() { sendAuth(); });
        QObject::connect(center_, &QTcpSocket::readyRead, this,
                         [this]() { onCenterReady(); });
        QObject::connect(group_, &QTcpSocket::connected, this,
                         [this]() {
                             // The heartbeat starts with the connection, not
                             // after the join: a group server that accepts the
                             // connection but never answers the join is stuck
                             // in exactly the same way, and the client must
                             // not wait for the join forever.
                             startHeartbeat();
                             sendJoin(dispatchInfo());
                         });
        QObject::connect(group_, &QTcpSocket::readyRead, this,
                         [this]() { onGroupReady(); });
        QObject::connect(group_, &QTcpSocket::disconnected, this,
                         [this]() { onGroupDisconnected(); });
        QObject::connect(group_, &QTcpSocket::errorOccurred, this,
                         [this](QAbstractSocket::SocketError) {
                             onGroupUnreachable(group_->errorString().toStdString());
                         });
        QObject::connect(center_, &QTcpSocket::disconnected, this,
                         [this]() { onCenterDisconnected(); });
        QObject::connect(reconnectTimer_, &QTimer::timeout, this,
                         [this]() { reconnect(); });
        QObject::connect(authTimer_, &QTimer::timeout, this,
                         [this]() { onAuthTimeout(); });
        QObject::connect(heartbeatTimer_, &QTimer::timeout, this,
                         [this]() { sendHeartbeat(); });
        QObject::connect(heartbeatTimeoutTimer_, &QTimer::timeout, this,
                         [this]() { onHeartbeatTimeout(); });
    }

    ~GroupRecoverySession() override { stop(); }

    void start() {
        stopped_ = false;
        connectCenter();
    }

    void stop() {
        stopped_ = true;
        reconnectTimer_->stop();
        authTimer_->stop();
        heartbeatTimer_->stop();
        heartbeatTimeoutTimer_->stop();
        heartbeatPending_ = false;
        center_->abort();
        group_->abort();
        centerBuffer_.clear();
        groupBuffer_.clear();
        setReady(false, "session stopped");
        setConnectionState(GroupConnectionState::Stopped,
                           GroupServerFailure::None, "session stopped");
    }

    bool ready() const { return ready_; }

    // Server-assigned group membership reported in group.join.resp.
    // primary=true identifies the single primary player of the group;
    // the group server guarantees at most one primary per group.
    bool primary() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return primary_;
    }

    std::uint32_t groupId() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return groupId_;
    }

    // Sends an opaque application payload (e.g. BusinessPayload(Json)) over
    // the group member connection. Fails immediately when the group server is
    // unavailable, so the caller can retry after ready() is true.
    bool sendBytes(const Bytes& wire, std::string* error = nullptr) {
        if (!ready_) {
            if (error) {
                *error = "group server is not connected";
            }
            return false;
        }
        group_->write(TcpFrame::encode(bytesToQByteArray(wire)));
        if (!group_->flush()) {
            if (error) {
                *error = "group server send failed";
            }
            return false;
        }
        return true;
    }

    // The state of the connection to the group server.
    GroupConnectionStatus status() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return status_;
    }

    void setStatusHandler(StatusHandler handler) {
        std::lock_guard<std::mutex> lock(mutex_);
        statusHandler_ = std::move(handler);
    }

    DispatchInfo dispatchInfo() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return dispatch_;
    }

    void setDataHandler(DataHandler handler) { dataHandler_ = std::move(handler); }
    void setStateHandler(StateHandler handler) { stateHandler_ = std::move(handler); }

    // Called for group.send.resp and group.data.send.resp. A false result
    // means the target could not be reached; retry policy stays with the
    // application.
    void setSendResultHandler(SendResultHandler handler) {
        sendResultHandler_ = std::move(handler);
    }

    // Sends an ordinary group message. Fails immediately when the group
    // server is unavailable, so the caller can retry after ready() is true.
    bool send(const QJsonObject& message, std::string* error = nullptr) {
        if (!ready_) {
            if (error) {
                *error = "group server is not connected";
            }
            return false;
        }
        Bytes wire;
        if (!encodeGroupControl(message, &wire)) {
            if (error) {
                *error = "encode message failed";
            }
            return false;
        }
        group_->write(TcpFrame::encode(bytesToQByteArray(wire)));
        if (!group_->flush()) {
            if (error) {
                *error = "group server send failed";
            }
            return false;
        }
        return true;
    }

    // Reconnects to the group server using the already learned dispatch
    // information, without repeating the upper server authentication.
    void reconnectGroupServer() {
        if (stopped_) {
            return;
        }
        DispatchInfo info = dispatchInfo();
        if (info.host.empty() || info.port == 0) {
            scheduleReconnect();
            return;
        }
        connectGroup(info);
    }

private:
    static std::uint64_t nowMs() {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }

    // The delay of the next reconnect: it grows exponentially and is spread
    // with a jitter, so that the members of a group that all lost the server
    // do not come back at the same moment.
    int nextReconnectDelay() const {
        const int base = std::max(50, options_.reconnectBaseDelayMs);
        const int growth =
            std::min(1 << std::max(0, std::min(reconnectAttempts_ - 1, 6)), 64);
        int delay = base * growth;
        delay = std::min(delay, std::max(base, options_.reconnectMaxDelayMs));
        if (options_.reconnectJitterMs > 0) {
            delay += static_cast<int>(std::rand() % (options_.reconnectJitterMs + 1));
        }
        return std::max(50, delay);
    }

    // Records the state of the connection to the group server.
    void setConnectionState(GroupConnectionState state,
                            GroupServerFailure failure,
                            const std::string& error) {
        StatusHandler handler;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool changed = status_.state != state ||
                                 status_.failure != failure ||
                                 status_.error != error;
            status_.state = state;
            status_.failure = failure;
            status_.error = error;
            if (changed) {
                status_.lastTransitionMs = nowMs();
            }
            handler = statusHandler_;
        }
        if (handler) {
            handler(status());
        }
    }

    void setConnectionTarget(const std::string& host, std::uint16_t port) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.groupServerHost = host;
        status_.groupServerPort = port;
    }

    void bumpFailures(GroupServerFailure failure, const std::string& error) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++status_.consecutiveFailures;
            status_.failure = failure;
            status_.error = error;
        }
        reportGroupServer(failure, error);
    }

    void clearFailures() {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.consecutiveFailures = 0;
        status_.failure = GroupServerFailure::None;
        status_.error.clear();
    }

    // Tells the upper server that the group server cannot be used, so that it
    // stops dispatching new members to it.
    void reportGroupServer(GroupServerFailure failure, const std::string& error) {
        if (!options_.reportUnreachable || center_->state() != QAbstractSocket::ConnectedState) {
            return;
        }
        const DispatchInfo info = dispatchInfo();
        reportedUnavailable_ = info.host + ":" + std::to_string(info.port);
        QJsonObject report;
        report.insert(QStringLiteral("kind"),
                      QStringLiteral("group.server.report"));
        report.insert(QStringLiteral("requestId"),
                      static_cast<qint64>(++reportRequestId_));
        report.insert(QStringLiteral("guid"),
                      QString::fromStdString(options_.guid));
        report.insert(QStringLiteral("reason"),
                      failure == GroupServerFailure::Unresponsive
                          ? QStringLiteral("unresponsive")
                          : QStringLiteral("unreachable"));
        report.insert(QStringLiteral("error"), QString::fromStdString(error));
        report.insert(QStringLiteral("host"), QString::fromStdString(info.host));
        report.insert(QStringLiteral("port"), static_cast<int>(info.port));
        // The group the member belongs to. The instance may be gone by now,
        // so the upper server cannot look the group up in its registry of the
        // running instances any more.
        report.insert(QStringLiteral("groupId"), static_cast<int>(info.groupId));
        Bytes wire;
        if (!encodeGroupControl(report, &wire)) {
            return;
        }
        center_->write(TcpFrame::encode(bytesToQByteArray(wire)));
        center_->flush();
    }

    // Reports that the group server works again, so that the upper server
    // dispatches members to it once more.
    void reportGroupServerAvailable() {
        if (!options_.reportUnreachable || reportedUnavailable_.empty() ||
            center_->state() != QAbstractSocket::ConnectedState) {
            return;
        }
        const DispatchInfo info = dispatchInfo();
        if (info.host + ":" + std::to_string(info.port) != reportedUnavailable_) {
            return;
        }
        reportedUnavailable_.clear();

        QJsonObject report;
        report.insert(QStringLiteral("kind"),
                      QStringLiteral("group.server.report"));
        report.insert(QStringLiteral("requestId"),
                      static_cast<qint64>(++reportRequestId_));
        report.insert(QStringLiteral("guid"),
                      QString::fromStdString(options_.guid));
        report.insert(QStringLiteral("reason"), QStringLiteral("available"));
        report.insert(QStringLiteral("host"), QString::fromStdString(info.host));
        report.insert(QStringLiteral("port"), static_cast<int>(info.port));
        report.insert(QStringLiteral("groupId"), static_cast<int>(info.groupId));
        Bytes wire;
        if (!encodeGroupControl(report, &wire)) {
            return;
        }
        center_->write(TcpFrame::encode(bytesToQByteArray(wire)));
        center_->flush();
    }

    void connectCenter() {
        center_->abort();
        centerBuffer_.clear();
        center_->connectToHost(QString::fromStdString(options_.centerHost),
                               options_.centerPort);
        authTimer_->start(std::max(100, options_.authTimeoutMs));
        setConnectionState(GroupConnectionState::Authenticating,
                           GroupServerFailure::None, {});
    }

    void sendAuth() {
        QJsonObject request;
        request.insert(QStringLiteral("kind"), QStringLiteral("group.auth.req"));
        request.insert(QStringLiteral("requestId"), 1);
        request.insert(QStringLiteral("account"),
                       QString::fromStdString(options_.account));
        request.insert(QStringLiteral("password"),
                       QString::fromStdString(options_.password));
        request.insert(QStringLiteral("guid"),
                       QString::fromStdString(options_.guid));
        request.insert(QStringLiteral("name"),
                       QString::fromStdString(options_.name));
        // A member that was dispatched to a group server before proves with
        // the dispatch token that it belongs to the group. The upper server
        // needs it to let the member back in when the group server was
        // reported as unusable: without the address the member could never
        // come back and tell the upper server that the instance works again.
        const DispatchInfo info = dispatchInfo();
        if (!info.dispatchToken.empty()) {
            request.insert(QStringLiteral("dispatchToken"),
                           QString::fromStdString(info.dispatchToken));
        }
        Bytes wire;
        if (!encodeGroupControl(request, &wire)) {
            return;
        }
        center_->write(TcpFrame::encode(bytesToQByteArray(wire)));
        center_->flush();
    }

    void connectGroup(const DispatchInfo& info) {
        group_->abort();
        groupBuffer_.clear();
        heartbeatTimeoutTimer_->stop();
        setReady(false, {});
        setConnectionTarget(info.host, info.port);
        // The classification of the last failure stays visible while the
        // client tries to come back: only a successful join clears it.
        const GroupConnectionStatus current = status();
        setConnectionState(GroupConnectionState::Connecting, current.failure,
                           current.error);
        group_->connectToHost(QString::fromStdString(info.host), info.port);
    }

    void sendJoin(const DispatchInfo& info) {
        QJsonObject join;
        join.insert(QStringLiteral("kind"), QStringLiteral("group.join.req"));
        join.insert(QStringLiteral("requestId"), 2);
        join.insert(QStringLiteral("guid"),
                    QString::fromStdString(options_.guid));
        join.insert(QStringLiteral("name"),
                    QString::fromStdString(options_.name));
        if (!info.dispatchToken.empty()) {
            join.insert(QStringLiteral("token"),
                        QString::fromStdString(info.dispatchToken));
        }
        Bytes wire;
        if (!encodeGroupControl(join, &wire)) {
            return;
        }
        group_->write(TcpFrame::encode(bytesToQByteArray(wire)));
        group_->flush();
        setConnectionState(GroupConnectionState::Joining,
                           GroupServerFailure::None, {});
    }

    // Starts the heartbeat that confirms the group server is still serving.
    void startHeartbeat() {
        if (options_.heartbeatIntervalMs <= 0) {
            return;
        }
        heartbeatTimer_->start();
        sendHeartbeat();
    }

    // Asks the group server whether it is still serving.
    void sendHeartbeat() {
        if (options_.heartbeatIntervalMs <= 0) {
            return;
        }
        if (group_->state() != QAbstractSocket::ConnectedState) {
            return;
        }
        // A heartbeat that was not answered yet is still running and its
        // timeout is counting down. A new heartbeat must not push that
        // timeout further into the future: otherwise a group server that
        // never answers is never noticed as long as the interval of the
        // heartbeat is shorter than its timeout.
        if (heartbeatPending_) {
            return;
        }
        const QByteArray body(1, 'p');
        const QByteArray wire = encodeTcpHeartbeatPayload(body);
        group_->write(TcpFrame::encode(wire));
        if (!group_->flush()) {
            onGroupUnreachable("group server heartbeat failed to send");
            return;
        }
        heartbeatPending_ = true;
        heartbeatTimeoutTimer_->start(
            std::max(200, options_.heartbeatTimeoutMs));
    }

    // The group server accepted the connection but does not answer: it is
    // stuck. The exit code of the process never reports this, so the client
    // has to notice it.
    void onHeartbeatTimeout() {
        if (!heartbeatPending_) {
            return;
        }
        heartbeatPending_ = false;
        onGroupUnresponsive("group server did not answer the heartbeat");
    }

    void onGroupUnreachable(const std::string& error) {
        bumpFailures(GroupServerFailure::Unreachable, error);
        setConnectionState(GroupConnectionState::Degraded,
                           GroupServerFailure::Unreachable, error);
        heartbeatTimeoutTimer_->stop();
        heartbeatPending_ = false;
        heartbeatTimer_->stop();
        if (group_->state() != QAbstractSocket::UnconnectedState) {
            group_->abort();
        }
        scheduleReconnect();
    }

    void onGroupUnresponsive(const std::string& error) {
        bumpFailures(GroupServerFailure::Unresponsive, error);
        setConnectionState(GroupConnectionState::Degraded,
                           GroupServerFailure::Unresponsive, error);
        heartbeatTimeoutTimer_->stop();
        heartbeatPending_ = false;
        if (group_->state() != QAbstractSocket::UnconnectedState) {
            group_->abort();
        }
        scheduleReconnect();
    }

    void onCenterReady() {
        centerBuffer_.append(center_->readAll());
        Bytes frame;
        while (takeFrame(&centerBuffer_, &frame)) {
            if (!isGroupControl(frame)) {
                continue;
            }
            QJsonObject value;
            if (!decodeGroupControl(frame, &value)) {
                continue;
            }
            const auto kind = value.value(QStringLiteral("kind")).toString();
            if (kind == QLatin1String("group.auth.resp")) {
                authTimer_->stop();
                if (!value.value(QStringLiteral("ok")).toBool()) {
                    setReady(false, value.value(QStringLiteral("error"))
                                        .toString()
                                        .toStdString());
                    scheduleReconnect();
                    continue;
                }
                DispatchInfo info;
                if (!parseDispatchInfo(frame, &info)) {
                    // The upper server may authenticate successfully before
                    // a restarted group server has re-registered itself.
                    setReady(false, "upper server did not provide a group server");
                    scheduleReconnect();
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    dispatch_ = info;
                }
                connectGroup(info);
            }
        }
    }

    void onGroupReady() {
        groupBuffer_.append(group_->readAll());
        Bytes frame;
        while (takeFrame(&groupBuffer_, &frame)) {
            if (options_.heartbeatIntervalMs > 0) {
                // The answer of a heartbeat is not a group control frame.
                QByteArray body;
                if (decodeTcpHeartbeatReplyPayload(
                        bytesToQByteArray(frame),
                        QByteArray::fromStdString(options_.heartbeatReplySuffix),
                        body)) {
                    heartbeatPending_ = false;
                    heartbeatTimeoutTimer_->stop();
                    continue;
                }
            }
            if (isGroupControl(frame)) {
                QJsonObject value;
                if (decodeGroupControl(frame, &value)) {
                    const QString kind =
                        value.value(QStringLiteral("kind")).toString();
                    if (kind == QLatin1String("group.join.resp")) {
                        if (value.value(QStringLiteral("ok")).toBool()) {
                            {
                                std::lock_guard<std::mutex> lock(mutex_);
                                primary_ = value.value(QStringLiteral("primary")).toBool();
                                groupId_ = value.value(QStringLiteral("groupId"))
                                               .toVariant().toUInt();
                            }
                            setReady(true, {});
                            clearFailures();
                            setConnectionState(GroupConnectionState::Ready,
                                               GroupServerFailure::None, {});
                            // The group server answers again: it works.
                            reportGroupServerAvailable();
                        } else {
                            setReady(false,
                                     value.value(QStringLiteral("error"))
                                         .toString()
                                         .toStdString());
                            scheduleReconnect();
                        }
                        continue;
                    }
                    if (kind == QLatin1String("group.send.resp") &&
                        sendResultHandler_) {
                        sendResultHandler_(
                            value.value(QStringLiteral("ok")).toBool(),
                            value.value(QStringLiteral("error"))
                                .toString()
                                .toStdString());
                    }
                }
            } else {
                GroupDataRouting routing;
                Bytes body;
                if (decodeGroupDataMessage(frame, &routing, &body) &&
                    routing.kind == kGroupDataSendResponse &&
                    sendResultHandler_) {
                    sendResultHandler_(routing.ok, routing.error);
                }
            }
            if (dataHandler_) {
                dataHandler_(frame);
            }
        }
    }

    void onGroupDisconnected() {
        setReady(false, "group server connection lost");
        heartbeatTimer_->stop();
        heartbeatTimeoutTimer_->stop();
        heartbeatPending_ = false;

        // The disconnect is often the consequence of the client cutting a
        // group server that stopped answering. The classification of that
        // failure is the interesting one and must not be replaced by the
        // generic "connection lost".
        const GroupConnectionStatus current = status();
        if (current.failure == GroupServerFailure::Unresponsive) {
            setConnectionState(GroupConnectionState::Degraded, current.failure,
                               current.error);
            scheduleReconnect();
            return;
        }

        // The connection is gone: the server is not reachable.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++status_.consecutiveFailures;
        }
        setConnectionState(GroupConnectionState::Degraded,
                           GroupServerFailure::Unreachable,
                           "group server connection lost");
        reportGroupServer(GroupServerFailure::Unreachable,
                          "group server connection lost");
        scheduleReconnect();
    }

    void onCenterDisconnected() {
        if (stopped_) {
            return;
        }
        setReady(false, "upper server connection lost");
        scheduleReconnect();
    }

    void onAuthTimeout() {
        if (ready_) {
            return;
        }
        // The socket may be connected but the auth response missing: retry.
        if (center_->state() == QAbstractSocket::ConnectedState) {
            sendAuth();
        }
        authTimer_->start(std::max(100, options_.authTimeoutMs));
    }

    void reconnect() {
        if (stopped_) {
            return;
        }
        // The counter counts the reconnects that were really made.
        ++reconnectAttempts_;
        // Re-authenticate at the upper server: it also refreshes the dispatch
        // information in case the group server moved to another port. Reuse a
        // healthy upper connection; tearing it down would add another
        // disconnect/reconnect cycle without buying anything.
        if (center_->state() == QAbstractSocket::ConnectedState) {
            centerBuffer_.clear();
            sendAuth();
        } else {
            connectCenter();
        }
    }

    void scheduleReconnect() {
        if (stopped_ || reconnectTimer_->isActive()) {
            return;
        }
        const int failures = status().consecutiveFailures;
        if (options_.maxConsecutiveFailures > 0 &&
            failures >= options_.maxConsecutiveFailures) {
            // The group server stays broken; stop hammering it and let the
            // application decide.
            setConnectionState(GroupConnectionState::Degraded,
                               status().failure, status().error);
            return;
        }
        const int delay = nextReconnectDelay();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            status_.lastReconnectDelayMs = delay;
            status_.reconnectAttempts = reconnectAttempts_;
        }
        reconnectTimer_->start(delay);
    }

    void setReady(bool ready, const std::string& error) {
        const bool changed = ready != ready_;
        ready_ = ready;
        if (changed && stateHandler_) {
            stateHandler_(ready, error);
        }
    }

    static bool takeFrame(QByteArray* buffer, Bytes* frame) {
        if (buffer->size() < 4) {
            return false;
        }
        const auto* raw =
            reinterpret_cast<const quint8*>(buffer->constData());
        const quint32 length =
            (static_cast<quint32>(raw[0]) << 24) |
            (static_cast<quint32>(raw[1]) << 16) |
            (static_cast<quint32>(raw[2]) << 8) |
            static_cast<quint32>(raw[3]);
        if (buffer->size() < 4 + static_cast<int>(length)) {
            return false;
        }
        const QByteArray body = buffer->mid(4, static_cast<int>(length));
        buffer->remove(0, 4 + static_cast<int>(length));
        *frame = qByteArrayToBytes(body);
        return true;
    }

    GroupRecoveryOptions options_;
    QTcpSocket* center_ = nullptr;
    QTcpSocket* group_ = nullptr;
    QTimer* reconnectTimer_ = nullptr;
    QTimer* authTimer_ = nullptr;
    QTimer* heartbeatTimer_ = nullptr;
    QTimer* heartbeatTimeoutTimer_ = nullptr;
    QByteArray centerBuffer_;
    QByteArray groupBuffer_;
    mutable std::mutex mutex_;
    DispatchInfo dispatch_;
    GroupConnectionStatus status_;
    StatusHandler statusHandler_;
    bool ready_ = false;
    bool primary_ = false;
    std::uint32_t groupId_ = 0;
    bool stopped_ = false;
    bool heartbeatPending_ = false;
    int reconnectAttempts_ = 0;
    // The group server that was reported as unusable, "host:port".
    std::string reportedUnavailable_;
    std::uint64_t reportRequestId_ = 0;
    DataHandler dataHandler_;
    StateHandler stateHandler_;
    SendResultHandler sendResultHandler_;
};

} // namespace sc::sdk
