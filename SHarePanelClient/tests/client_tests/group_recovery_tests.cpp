#include "group_recovery_tests.h"

#include <cassert>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <QByteArray>
#include <QEventLoop>
#include <QHostAddress>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Net/TcpControlChannel.h"
#include "SharePanel/SDK/GroupRecovery.h"

namespace sc::tests {

using sp_index_type = decltype(QByteArray().size());

namespace {

constexpr int kWaitTimeoutMs = 5000;

QByteArray frameFor(const QJsonObject& value) {
    Bytes wire;
    assert(encodeGroupControl(value, &wire));
    return TcpFrame::encode(bytesToQByteArray(wire));
}

// Takes one raw frame out of the buffer.
bool takeFrame(QByteArray* buffer, QByteArray* body) {
    if (buffer->size() < 4) {
        return false;
    }
    const auto* raw = reinterpret_cast<const quint8*>(buffer->constData());
    const quint32 length = (static_cast<quint32>(raw[0]) << 24) |
                           (static_cast<quint32>(raw[1]) << 16) |
                           (static_cast<quint32>(raw[2]) << 8) |
                           static_cast<quint32>(raw[3]);
    if (length > 1024u * 1024u ||
        buffer->size() < 4 + static_cast<sp_index_type>(length)) {
        return false;
    }
    *body = buffer->mid(4, static_cast<sp_index_type>(length));
    buffer->remove(0, 4 + static_cast<sp_index_type>(length));
    return true;
}

bool takeJson(QByteArray* buffer, QJsonObject* out) {
    QByteArray body;
    if (!takeFrame(buffer, &body)) {
        return false;
    }
    const Bytes wire = qByteArrayToBytes(body);
    return isGroupControl(wire) && decodeGroupControl(wire, out);
}

void sendJson(QTcpSocket* socket, const QJsonObject& value) {
    socket->write(frameFor(value));
    socket->flush();
}

bool waitUntil(const std::function<bool()>& predicate,
               int timeoutMs = kWaitTimeoutMs) {
    if (predicate()) {
        return true;
    }
    QEventLoop loop;
    QTimer timeout;
    QTimer poll;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(&poll, &QTimer::timeout, &loop, [&]() {
        if (predicate()) {
            loop.quit();
        }
    });
    timeout.start(timeoutMs);
    poll.start(10);
    loop.exec();
    return predicate();
}

class FakeUpperServer final : public QObject {
public:
    quint16 port() const { return server_.serverPort(); }
    int authRequests() const { return authRequests_; }
    const QJsonObject& lastAuth() const { return lastAuth_; }
    const std::vector<QJsonObject>& reports() const { return reports_; }

    void setGroupServer(std::string host, quint16 port, std::string token) {
        host_ = std::move(host);
        port_ = port;
        token_ = std::move(token);
    }

    void setDispatchAfter(int authCount) {
        authsBeforeDispatch_ = authCount;
    }

    FakeUpperServer() {
        assert(server_.listen(QHostAddress::LocalHost, 0));
        QObject::connect(&server_, &QTcpServer::newConnection, this,
                         [this]() { acceptConnections(); });
    }

private:
    void acceptConnections() {
        while (server_.hasPendingConnections()) {
            QTcpSocket* socket = server_.nextPendingConnection();
            sockets_.push_back(socket);
            QObject::connect(socket, &QTcpSocket::readyRead, this,
                             [this, socket]() { onReady(socket); });
            QObject::connect(socket, &QTcpSocket::disconnected, socket,
                             &QObject::deleteLater);
        }
    }

    void onReady(QTcpSocket* socket) {
        buffers_[socket].append(socket->readAll());
        QJsonObject value;
        while (takeJson(&buffers_[socket], &value)) {
            const QString kind = value.value(QStringLiteral("kind")).toString();
            if (kind == QLatin1String("group.server.report")) {
                reports_.push_back(value);
                continue;
            }
            if (kind != QLatin1String("group.auth.req")) {
                continue;
            }
            ++authRequests_;
            lastAuth_ = value;

            QJsonObject reply;
            reply.insert(QStringLiteral("kind"),
                         QStringLiteral("group.auth.resp"));
            reply.insert(QStringLiteral("requestId"),
                         value.value(QStringLiteral("requestId")));
            reply.insert(QStringLiteral("ok"), true);
            reply.insert(QStringLiteral("error"), QString());
            reply.insert(QStringLiteral("groupId"), 1001);
            reply.insert(QStringLiteral("guid"),
                         value.value(QStringLiteral("guid")));
            reply.insert(QStringLiteral("name"),
                         value.value(QStringLiteral("name")));
            if (authRequests_ > authsBeforeDispatch_) {
                reply.insert(QStringLiteral("groupServerHost"),
                             QString::fromStdString(host_));
                reply.insert(QStringLiteral("groupServerPort"),
                             static_cast<int>(port_));
                reply.insert(QStringLiteral("dispatchToken"),
                             QString::fromStdString(token_));
            }
            sendJson(socket, reply);
        }
    }

    QTcpServer server_;
    std::vector<QTcpSocket*> sockets_;
    QHash<QTcpSocket*, QByteArray> buffers_;
    std::string host_ = "127.0.0.1";
    quint16 port_ = 0;
    std::string token_;
    int authsBeforeDispatch_ = 0;
    int authRequests_ = 0;
    QJsonObject lastAuth_;
    std::vector<QJsonObject> reports_;
};

class FakeGroupServer final : public QObject {
public:
    quint16 port() const { return server_.serverPort(); }
    int joinRequests() const { return joinRequests_; }
    const QJsonObject& lastJoin() const { return lastJoin_; }
    const std::vector<QJsonObject>& messages() const { return messages_; }

    void setDispatchToken(std::string token) { token_ = std::move(token); }

    void setFailNextSend(std::string error) {
        failNextSend_ = true;
        nextSendError_ = std::move(error);
    }

    // A group server that stopped answering: it accepted the member and then
    // got stuck.
    void setStuck(bool stuck) { stuck_ = stuck; }

    int heartbeats() const { return heartbeats_; }

    FakeGroupServer() {
        assert(server_.listen(QHostAddress::LocalHost, 0));
        QObject::connect(&server_, &QTcpServer::newConnection, this,
                         [this]() { acceptConnections(); });
    }

    void dropConnections() {
        for (QTcpSocket* socket : sockets_) {
            if (socket) {
                socket->abort();
            }
        }
    }

private:
    void acceptConnections() {
        while (server_.hasPendingConnections()) {
            QTcpSocket* socket = server_.nextPendingConnection();
            sockets_.push_back(socket);
            QObject::connect(socket, &QTcpSocket::readyRead, this,
                             [this, socket]() { onReady(socket); });
            QObject::connect(socket, &QTcpSocket::disconnected, socket,
                             &QObject::deleteLater);
        }
    }

    void onReady(QTcpSocket* socket) {
        buffers_[socket].append(socket->readAll());
        QByteArray body;
        while (takeFrame(&buffers_[socket], &body)) {
            if (body.startsWith("SHBQ")) {
                ++heartbeats_;
                if (stuck_) {
                    // The group server does not answer any more.
                    continue;
                }
                QByteArray answer = body;
                answer.replace(0, 4, "SHBP");
                answer += "!!";
                socket->write(TcpFrame::encode(answer));
                socket->flush();
                continue;
            }
            const Bytes wire = qByteArrayToBytes(body);
            if (!isGroupControl(wire) || !decodeGroupControl(wire, &value)) {
                continue;
            }
            const QString kind =
                value.value(QStringLiteral("kind")).toString();
            if (kind == QLatin1String("group.join.req")) {
                ++joinRequests_;
                lastJoin_ = value;
                const bool ok =
                    token_ ==
                    value.value(QStringLiteral("token")).toString().toStdString();
                QJsonObject reply;
                reply.insert(QStringLiteral("kind"),
                             QStringLiteral("group.join.resp"));
                reply.insert(QStringLiteral("requestId"),
                             value.value(QStringLiteral("requestId")));
                reply.insert(QStringLiteral("ok"), ok);
                reply.insert(QStringLiteral("error"),
                             ok ? QString() : QStringLiteral("invalid token"));
                sendJson(socket, reply);
                continue;
            }

            messages_.push_back(value);
            const bool ok = !failNextSend_;
            std::string error;
            if (failNextSend_) {
                error = nextSendError_;
                failNextSend_ = false;
                nextSendError_.clear();
            }
            QJsonObject reply;
            reply.insert(QStringLiteral("kind"),
                         QStringLiteral("group.send.resp"));
            reply.insert(QStringLiteral("requestId"),
                         value.value(QStringLiteral("requestId")));
            reply.insert(QStringLiteral("ok"), ok);
            reply.insert(QStringLiteral("error"),
                         QString::fromStdString(error));
            sendJson(socket, reply);
        }
    }

    QTcpServer server_;
    std::vector<QTcpSocket*> sockets_;
    QHash<QTcpSocket*, QByteArray> buffers_;
    std::string token_;
    bool failNextSend_ = false;
    std::string nextSendError_;
    int joinRequests_ = 0;
    int heartbeats_ = 0;
    bool stuck_ = false;
    QJsonObject lastJoin_;
    QJsonObject value;
    std::vector<QJsonObject> messages_;
};

void testParseDispatchInfo() {
    const Bytes validWire = []() {
        QJsonObject value;
        value.insert(QStringLiteral("kind"), QStringLiteral("group.auth.resp"));
        value.insert(QStringLiteral("ok"), true);
        value.insert(QStringLiteral("groupServerHost"),
                     QStringLiteral("192.0.2.10"));
        value.insert(QStringLiteral("groupServerPort"), 19101);
        value.insert(QStringLiteral("dispatchToken"),
                     QStringLiteral("token-1"));
        Bytes wire;
        assert(encodeGroupControl(value, &wire));
        return wire;
    }();

    sdk::DispatchInfo info;
    assert(sdk::parseDispatchInfo(validWire, &info));
    assert(info.host == "192.0.2.10");
    assert(info.port == 19101);
    assert(info.dispatchToken == "token-1");

    const Bytes missingPort = []() {
        QJsonObject value;
        value.insert(QStringLiteral("kind"), QStringLiteral("group.auth.resp"));
        value.insert(QStringLiteral("ok"), true);
        value.insert(QStringLiteral("groupServerHost"),
                     QStringLiteral("192.0.2.10"));
        Bytes wire;
        assert(encodeGroupControl(value, &wire));
        return wire;
    }();
    assert(!sdk::parseDispatchInfo(missingPort, &info));

    const Bytes failed = []() {
        QJsonObject value;
        value.insert(QStringLiteral("kind"), QStringLiteral("group.auth.resp"));
        value.insert(QStringLiteral("ok"), false);
        Bytes wire;
        assert(encodeGroupControl(value, &wire));
        return wire;
    }();
    assert(!sdk::parseDispatchInfo(failed, &info));
}

void testRecoverySession() {
    FakeUpperServer upper;
    FakeGroupServer group;
    const std::string token = "dispatch-token-42";
    group.setDispatchToken(token);
    upper.setGroupServer("127.0.0.1", group.port(), token);

    sdk::GroupRecoveryOptions options;
    options.centerHost = "127.0.0.1";
    options.centerPort = upper.port();
    options.account = "alice";
    options.password = "secret";
    options.guid = "guid-recovery";
    options.name = "recovery-client";
    options.reconnectDelayMs = 50;
    options.authTimeoutMs = 1000;

    sdk::GroupRecoverySession session(options);
    std::vector<bool> states;
    std::vector<Bytes> received;
    std::vector<std::pair<bool, std::string>> sendResults;
    session.setStateHandler([&](bool ready, const std::string&) {
        states.push_back(ready);
    });
    session.setDataHandler(
        [&](const Bytes& wire) { received.push_back(wire); });
    session.setSendResultHandler(
        [&](bool ok, const std::string& error) {
            sendResults.emplace_back(ok, error);
        });

    QJsonObject message;
    message.insert(QStringLiteral("kind"), QStringLiteral("group.send.req"));
    message.insert(QStringLiteral("requestId"), 1);
    message.insert(QStringLiteral("targetGuid"), QStringLiteral("guid-bob"));

    std::string error;
    assert(!session.send(message, &error));
    assert(error == "group server is not connected");

    session.start();
    assert(waitUntil([&]() { return session.ready(); }));
    assert(upper.authRequests() == 1);
    assert(upper.lastAuth().value(QStringLiteral("account")).toString() ==
           QStringLiteral("alice"));
    assert(upper.lastAuth().value(QStringLiteral("password")).toString() ==
           QStringLiteral("secret"));
    assert(group.joinRequests() == 1);
    assert(group.lastJoin().value(QStringLiteral("token")).toString() ==
           QString::fromStdString(token));
    assert(session.dispatchInfo().port == group.port());
    assert(session.dispatchInfo().dispatchToken == token);
    assert(!states.empty() && states.back());

    assert(session.send(message, &error));
    assert(waitUntil([&]() {
        return group.messages().size() == 1 && received.size() == 1 &&
               sendResults.size() == 1;
    }));
    assert(sendResults.front().first);
    assert(sendResults.front().second.empty());

    // A target that cannot be reached must be reported to the application.
    group.setFailNextSend("target group server is not available");
    assert(session.send(message, &error));
    assert(waitUntil([&]() {
        return group.messages().size() == 2 && received.size() == 2 &&
               sendResults.size() == 2;
    }));
    assert(!sendResults[1].first);
    assert(sendResults[1].second.find("target group server") !=
           std::string::npos);

    group.dropConnections();
    assert(waitUntil([&]() { return !session.ready(); }));
    assert(waitUntil([&]() { return group.joinRequests() == 2; }));
    assert(waitUntil([&]() { return session.ready(); }));
    assert(upper.authRequests() >= 2);
    assert(session.dispatchInfo().port == group.port());

    assert(session.send(message, &error));
    assert(waitUntil([&]() {
        return group.messages().size() == 3 && received.size() == 3 &&
               sendResults.size() == 3;
    }));
    assert(sendResults.back().first);

    QJsonObject delivered;
    assert(decodeGroupControl(received.back(), &delivered));
    assert(delivered.value(QStringLiteral("kind")).toString() ==
           QStringLiteral("group.send.resp"));

    session.stop();
    assert(!session.ready());
}

void testRetriesWhenDispatchMissing() {
    FakeUpperServer upper;
    FakeGroupServer group;
    const std::string token = "dispatch-token-43";
    group.setDispatchToken(token);
    upper.setGroupServer("127.0.0.1", group.port(), token);
    upper.setDispatchAfter(1);

    sdk::GroupRecoveryOptions options;
    options.centerHost = "127.0.0.1";
    options.centerPort = upper.port();
    options.account = "alice";
    options.password = "secret";
    options.guid = "guid-recovery-2";
    options.name = "recovery-client-2";
    options.reconnectDelayMs = 50;
    options.authTimeoutMs = 1000;

    sdk::GroupRecoverySession session(options);
    session.start();
    assert(waitUntil([&]() { return session.ready(); }));
    assert(upper.authRequests() >= 2);
    assert(group.joinRequests() == 1);
    assert(session.dispatchInfo().port == group.port());
    assert(session.dispatchInfo().dispatchToken == token);
    session.stop();
}

// A group server that accepts the member and then gets stuck does not answer
// the heartbeat any more. The client has to notice it, tell the application
// that the group server is unresponsive and report it to the upper server.
void testDetectsStuckGroupServer() {
    FakeUpperServer upper;
    FakeGroupServer group;
    const std::string token = "dispatch-token-44";
    group.setDispatchToken(token);
    upper.setGroupServer("127.0.0.1", group.port(), token);

    sdk::GroupRecoveryOptions options;
    options.centerHost = "127.0.0.1";
    options.centerPort = upper.port();
    options.account = "alice";
    options.password = "secret";
    options.guid = "guid-stuck";
    options.name = "stuck-client";
    options.heartbeatIntervalMs = 150;
    options.heartbeatTimeoutMs = 150;
    options.reconnectBaseDelayMs = 50;
    options.reconnectMaxDelayMs = 200;

    sdk::GroupRecoverySession session(options);
    std::vector<sdk::GroupConnectionStatus> statuses;
    session.setStatusHandler([&](const sdk::GroupConnectionStatus& status) {
        statuses.push_back(status);
    });
    session.start();
    assert(waitUntil([&]() { return session.ready(); }));
    assert(waitUntil([&]() { return group.heartbeats() >= 1; }));

    // The group server stops answering.
    group.setStuck(true);

    assert(waitUntil([&]() {
        return session.status().failure ==
               sdk::GroupServerFailure::Unresponsive;
    }));
    const sdk::GroupConnectionStatus status = session.status();
    assert(status.state == sdk::GroupConnectionState::Degraded);
    assert(status.consecutiveFailures >= 1);
    assert(!status.error.empty());
    assert(status.groupServerPort == group.port());

    // The upper server is told that the group server does not work.
    assert(waitUntil([&]() { return !upper.reports().empty(); }));
    const QJsonObject& report = upper.reports().front();
    assert(report.value(QStringLiteral("kind")).toString() ==
           QStringLiteral("group.server.report"));
    assert(report.value(QStringLiteral("reason")).toString() ==
           QStringLiteral("unresponsive"));
    assert(report.value(QStringLiteral("guid")).toString() ==
           QStringLiteral("guid-stuck"));
    assert(report.value(QStringLiteral("port")).toInt() == group.port());

    // The application sees the transition.
    bool sawDegraded = false;
    for (const sdk::GroupConnectionStatus& entry : statuses) {
        if (entry.state == sdk::GroupConnectionState::Degraded) {
            sawDegraded = true;
        }
    }
    assert(sawDegraded);

    // The group server works again: the client tells the upper server, so that
    // it dispatches members to it once more.
    group.setStuck(false);
    assert(waitUntil([&]() {
        for (const QJsonObject& report : upper.reports()) {
            if (report.value(QStringLiteral("reason")).toString() ==
                QLatin1String("available")) {
                return true;
            }
        }
        return false;
    }, 15000));

    session.stop();
}

// A heartbeat interval that is shorter than the heartbeat timeout must not
// hide a stuck group server: the timeout counts from the heartbeat that was
// sent, so the client notices the stuck server after one timeout.
void testDetectsStuckGroupServerWithShortHeartbeatInterval() {
    FakeUpperServer upper;
    FakeGroupServer group;
    const std::string token = "dispatch-token-47";
    group.setDispatchToken(token);
    upper.setGroupServer("127.0.0.1", group.port(), token);

    sdk::GroupRecoveryOptions options;
    options.centerHost = "127.0.0.1";
    options.centerPort = upper.port();
    options.account = "alice";
    options.password = "secret";
    options.guid = "guid-stuck-short";
    options.name = "stuck-client-short";
    // The interval is shorter than the timeout: a new heartbeat must not
    // push the running timeout further into the future.
    options.heartbeatIntervalMs = 200;
    options.heartbeatTimeoutMs = 800;
    options.reconnectBaseDelayMs = 50;
    options.reconnectMaxDelayMs = 200;

    sdk::GroupRecoverySession session(options);
    session.start();
    assert(waitUntil([&]() { return session.ready(); }));
    assert(waitUntil([&]() { return group.heartbeats() >= 1; }));

    // The group server stops answering.
    group.setStuck(true);

    // The client notices it after one timeout, although the interval is
    // shorter than the timeout.
    assert(waitUntil([&]() {
        return session.status().failure ==
               sdk::GroupServerFailure::Unresponsive;
    }));
    assert(session.status().state == sdk::GroupConnectionState::Degraded);
    assert(waitUntil([&]() { return !upper.reports().empty(); }));
    assert(upper.reports().front().value(QStringLiteral("reason")).toString() ==
           QStringLiteral("unresponsive"));

    session.stop();
}

// The member names the group it belongs to when it reports that the group
// server cannot be used: the instance may be gone by then, so the upper
// server cannot look the group up in the registry of the running instances
// any more.
void testReportNamesTheGroup() {
    FakeUpperServer upper;
    FakeGroupServer group;
    const std::string token = "dispatch-token-48";
    group.setDispatchToken(token);
    upper.setGroupServer("127.0.0.1", group.port(), token);

    sdk::GroupRecoveryOptions options;
    options.centerHost = "127.0.0.1";
    options.centerPort = upper.port();
    options.account = "alice";
    options.password = "secret";
    options.guid = "guid-report-group";
    options.name = "report-client";
    options.heartbeatIntervalMs = 200;
    options.heartbeatTimeoutMs = 800;

    sdk::GroupRecoverySession session(options);
    session.start();
    assert(waitUntil([&]() { return session.ready(); }));
    assert(session.dispatchInfo().groupId == 1001);

    group.setStuck(true);
    assert(waitUntil([&]() { return !upper.reports().empty(); }));
    const QJsonObject& report = upper.reports().front();
    assert(report.value(QStringLiteral("reason")).toString() ==
           QStringLiteral("unresponsive"));
    assert(report.value(QStringLiteral("groupId")).toInt() == 1001);

    session.stop();
}

// A member that authenticates again proves with the dispatch token that it
// belongs to the group: the upper server needs it to let the member back in
// when the group server was reported as unusable.
void testReconnectCarriesTheDispatchToken() {
    FakeUpperServer upper;
    FakeGroupServer group;
    const std::string token = "dispatch-token-49";
    group.setDispatchToken(token);
    upper.setGroupServer("127.0.0.1", group.port(), token);

    sdk::GroupRecoveryOptions options;
    options.centerHost = "127.0.0.1";
    options.centerPort = upper.port();
    options.account = "alice";
    options.password = "secret";
    options.guid = "guid-reconnect-token";
    options.name = "reconnect-token-client";
    options.heartbeatIntervalMs = 200;
    options.heartbeatTimeoutMs = 800;

    sdk::GroupRecoverySession session(options);
    session.start();
    assert(waitUntil([&]() { return session.ready(); }));
    assert(upper.authRequests() == 1);
    // The first authentication has no token: the member was not dispatched
    // anywhere yet.
    assert(upper.lastAuth().value(QStringLiteral("dispatchToken")).toString() ==
           QString());

    // The group server stops answering: the member reports it and comes back.
    group.setStuck(true);
    assert(waitUntil([&]() {
        return session.status().failure ==
               sdk::GroupServerFailure::Unresponsive;
    }));
    group.setStuck(false);
    assert(waitUntil([&]() { return upper.authRequests() >= 2; }));

    // The authentication of the member that comes back carries the token.
    assert(upper.lastAuth().value(QStringLiteral("dispatchToken")).toString() ==
           QString::fromStdString(token));

    session.stop();
}

// A group server that is not listening is unreachable, which is a different
// failure than a group server that is stuck.
void testDetectsUnreachableGroupServer() {
    FakeUpperServer upper;
    FakeGroupServer group;
    const std::string token = "dispatch-token-45";
    group.setDispatchToken(token);
    // The dispatch points at a port where nothing listens.
    upper.setGroupServer("127.0.0.1", 1, token);

    sdk::GroupRecoveryOptions options;
    options.centerHost = "127.0.0.1";
    options.centerPort = upper.port();
    options.account = "alice";
    options.password = "secret";
    options.guid = "guid-unreachable";
    options.name = "unreachable-client";
    options.heartbeatIntervalMs = 150;
    options.heartbeatTimeoutMs = 150;
    options.reconnectBaseDelayMs = 50;
    options.reconnectMaxDelayMs = 200;

    sdk::GroupRecoverySession session(options);
    session.start();

    // A refused connection is only reported after the retries of the
    // operating system, which take about four seconds on windows.
    assert(waitUntil([&]() {
        return session.status().failure ==
               sdk::GroupServerFailure::Unreachable;
    }, 15000));
    assert(session.status().state == sdk::GroupConnectionState::Degraded);

    assert(waitUntil([&]() { return !upper.reports().empty(); }));
    assert(upper.reports().front().value(QStringLiteral("reason")).toString() ==
           QStringLiteral("unreachable"));

    session.stop();
}

// The reconnect delay grows with every failure, so that the members of a group
// that all lost the server do not come back at the same moment.
void testReconnectDelayGrows() {
    FakeUpperServer upper;
    FakeGroupServer group;
    const std::string token = "dispatch-token-46";
    group.setDispatchToken(token);
    upper.setGroupServer("127.0.0.1", 1, token);

    sdk::GroupRecoveryOptions options;
    options.centerHost = "127.0.0.1";
    options.centerPort = upper.port();
    options.account = "alice";
    options.password = "secret";
    options.guid = "guid-backoff";
    options.name = "backoff-client";
    options.reconnectBaseDelayMs = 100;
    options.reconnectMaxDelayMs = 1000;
    options.reconnectJitterMs = 0;
    options.maxConsecutiveFailures = 0;

    sdk::GroupRecoverySession session(options);
    session.start();

    // Every round contains a refused connection, so the attempts come slowly.
    assert(waitUntil([&]() { return session.status().reconnectAttempts >= 2; },
                     20000));
    const int firstDelay = session.status().lastReconnectDelayMs;
    assert(waitUntil([&]() {
        return session.status().lastReconnectDelayMs > firstDelay;
    }, 20000));
    // The delay is bounded by the configured maximum.
    assert(session.status().lastReconnectDelayMs <= options.reconnectMaxDelayMs);

    session.stop();
}

} // namespace

void runGroupRecoveryTests() {
    testParseDispatchInfo();
    testRecoverySession();
    testRetriesWhenDispatchMissing();
    testDetectsStuckGroupServer();
    testDetectsStuckGroupServerWithShortHeartbeatInterval();
    testReportNamesTheGroup();
    testReconnectCarriesTheDispatchToken();
    testDetectsUnreachableGroupServer();
    testReconnectDelayGrows();
}

} // namespace sc::tests
