#include "intermediate_tests.h"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <QByteArray>
#include <QCoreApplication>
#include <QEventLoop>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <unordered_map>

#include "SharePanel/Group/GroupDirectory.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Intermediate/CenterExchangeRouter.h"
#include "SharePanel/Intermediate/ExchangePolicy.h"
#include "SharePanel/Net/TcpControlChannel.h"
#include "SharePanel/SDK/SharePanelServerSdk.h"

namespace sc::tests {
namespace {

using namespace sc::sdk;

// ---------------------------------------------------------------------------
// Fixture helpers
// ---------------------------------------------------------------------------

class TempDbGuard {
public:
    explicit TempDbGuard(const std::string& prefix) {
        const auto stamp = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        dir_ = std::filesystem::temp_directory_path() /
               (prefix + "_" + std::to_string(stamp));
        std::filesystem::create_directories(dir_);
        path_ = (dir_ / "groups.sqlite3").string();
    }

    ~TempDbGuard() {
        std::error_code error;
        std::filesystem::remove_all(dir_, error);
    }

    const std::string& path() const { return path_; }

private:
    std::filesystem::path dir_;
    std::string path_;
};

void waitUntil(const std::function<bool()>& predicate, int timeoutMs) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// Waits until the socket has data, driving the event loop meanwhile.
bool waitForReadable(QTcpSocket* socket, int timeoutMs) {
    QEventLoop loop;
    QObject::connect(socket, &QTcpSocket::readyRead, &loop, &QEventLoop::quit);
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    loop.exec();
    return socket->bytesAvailable() > 0;
}

constexpr const char* kMemberAccount = "gw-member-a";
constexpr const char* kMemberGuid = "guid-gw-member-a";
constexpr const char* kMemberPassword = "pw-gw-member-a";

// A second member of the same group; the peers table keeps one row per guid.
constexpr const char* kPeerAccount = "gw-member-c";
constexpr const char* kPeerGuid = "guid-gw-member-c";
constexpr const char* kPeerPassword = "pw-gw-member-c";

// A member of a different group; the intermediate server must refuse it.
constexpr const char* kOutsiderAccount = "gw-member-b";
constexpr const char* kOutsiderGuid = "guid-gw-member-b";
constexpr const char* kOutsiderPassword = "pw-gw-member-b";

// Creates a group with one member account plus a second group with another.
struct Fixture {
    TempDbGuard guard{"sharepanel_intermediate_test"};
    std::shared_ptr<GroupDirectory> directory;
    GroupInfo group;
    GroupInfo otherGroup;
};

Fixture makeFixture() {
    Fixture fixture;
    std::string error;
    fixture.directory = GroupDirectory::open(fixture.guard.path(), &error);
    assert(fixture.directory);

    assert(fixture.directory->verifySuperAdmin("admin", "admin", &error));

    assert(fixture.directory->createGroup("admin", "admin", "team-a", "pw-a",
                                           "Team A", 0, &fixture.group, &error,
                                           0));
    assert(fixture.directory->createGroup("admin", "admin", "team-b", "pw-b",
                                           "Team B", 0, &fixture.otherGroup,
                                           &error, 0));
    assert(fixture.group.groupId > 0);
    assert(fixture.otherGroup.groupId > 0);
    assert(fixture.group.groupId != fixture.otherGroup.groupId);

    ClientAccountInfo member;
    assert(fixture.directory->createClientAccount(
        "admin", "admin", kMemberAccount, kMemberGuid, fixture.group.groupId,
        kMemberPassword, "Member A", &member, &error, 0, true));
    assert(member.groupId == fixture.group.groupId);

    ClientAccountInfo peer;
    assert(fixture.directory->createClientAccount(
        "admin", "admin", kPeerAccount, kPeerGuid, fixture.group.groupId,
        kPeerPassword, "Member C", &peer, &error, 0, false));
    assert(peer.groupId == fixture.group.groupId);

    ClientAccountInfo outsider;
    assert(fixture.directory->createClientAccount(
        "admin", "admin", kOutsiderAccount, kOutsiderGuid,
        fixture.otherGroup.groupId, kOutsiderPassword, "Member B", &outsider,
        &error, 0, true));
    assert(outsider.groupId == fixture.otherGroup.groupId);

    return fixture;
}

// The upper server authenticates the member before it is dispatched to the
// intermediate server; the member record in the group store is the trace of
// that authentication.
bool authenticateMemberUpstream(const std::shared_ptr<GroupDirectory>& directory,
                               const char* account,
                               const char* password,
                               const char* guid,
                               const char* name) {
    GroupRoute route;
    route.transport = GroupTransport::Tcp;
    std::string error;
    return directory->authenticate(account, password, guid, name, route,
                                   nullptr, &error);
}

// ---------------------------------------------------------------------------
// Protocol helpers
// ---------------------------------------------------------------------------

QJsonObject joinRequest(const char* guid,
                        const char* name,
                        const QString& token = {}) {
    QJsonObject request;
    request.insert(QStringLiteral("kind"), QStringLiteral("group.join.req"));
    request.insert(QStringLiteral("requestId"), 1001);
    request.insert(QStringLiteral("guid"), QString::fromLatin1(guid));
    request.insert(QStringLiteral("name"), QString::fromLatin1(name));
    if (!token.isEmpty()) {
        request.insert(QStringLiteral("token"), token);
    }
    return request;
}

// Reads one group control frame of the given kind from the socket.
QJsonObject readControl(QTcpSocket* socket,
                         const QString& expectedKind,
                         int timeoutMs) {
    QByteArray buffer;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!waitForReadable(socket, 100)) {
            continue;
        }
        buffer += socket->readAll();
        while (buffer.size() >= 4) {
            // The frame length is a big endian 32 bit value.
            const auto* raw = reinterpret_cast<const quint8*>(buffer.constData());
            const quint32 length =
                (static_cast<quint32>(raw[0]) << 24) |
                (static_cast<quint32>(raw[1]) << 16) |
                (static_cast<quint32>(raw[2]) << 8) |
                static_cast<quint32>(raw[3]);
            if (buffer.size() < 4 + static_cast<int>(length)) {
                break;
            }
            const QByteArray body = buffer.mid(4, static_cast<int>(length));
            buffer.remove(0, 4 + static_cast<int>(length));
            if (!isGroupControl(qByteArrayToBytes(body))) {
                continue;
            }
            QJsonObject value;
            if (!decodeGroupControl(qByteArrayToBytes(body), &value)) {
                continue;
            }
            if (expectedKind.isEmpty() ||
                value.value(QStringLiteral("kind")).toString() == expectedKind) {
                return value;
            }
        }
    }
    return QJsonObject{};
}

// Sends one group control frame and waits for the matching response.
QJsonObject exchange(QTcpSocket* socket,
                     const QJsonObject& request,
                     const QString& expectedKind,
                     int timeoutMs = 3000) {
    // The group control frames carry a magic prefix, so they are built with
    // the shared encoder rather than as plain JSON.
    Bytes wire;
    assert(encodeGroupControl(request, &wire));
    socket->write(TcpFrame::encode(bytesToQByteArray(wire)));
    socket->flush();
    return readControl(socket, expectedKind, timeoutMs);
}

// Connects a member and lets it join the intermediate server.
QJsonObject joinMember(QTcpSocket* socket,
                       quint16 port,
                       const char* guid,
                       const char* name,
                       const QString& token = {}) {
    socket->connectToHost(QHostAddress::LocalHost, port);
    assert(socket->waitForConnected(2000));
    return exchange(socket, joinRequest(guid, name, token),
                    QStringLiteral("group.join.resp"));
}

// Reads one group data frame and decodes it.
bool readDataFrame(QTcpSocket* socket,
                   GroupDataRouting* routing,
                   Bytes* body,
                   int timeoutMs) {
    QByteArray buffer;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!waitForReadable(socket, 100)) {
            continue;
        }
        buffer += socket->readAll();
        while (buffer.size() >= 4) {
            const auto* raw =
                reinterpret_cast<const quint8*>(buffer.constData());
            const quint32 length =
                (static_cast<quint32>(raw[0]) << 24) |
                (static_cast<quint32>(raw[1]) << 16) |
                (static_cast<quint32>(raw[2]) << 8) |
                static_cast<quint32>(raw[3]);
            if (buffer.size() < 4 + static_cast<int>(length)) {
                break;
            }
            const QByteArray frame = buffer.mid(4, static_cast<int>(length));
            buffer.remove(0, 4 + static_cast<int>(length));
            if (decodeGroupDataMessage(qByteArrayToBytes(frame), routing, body)) {
                return true;
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Unit level checks
// ---------------------------------------------------------------------------

// The intermediate server entry point validates its own configuration.
void testIntermediateServerOptionValidation() {
    IntermediateServerOptions options;
    options.groupServer.enabled = true;

    IntermediateServerHandle server;
    // group id zero is rejected.
    options.groupId = 0;
    options.clientPort = 0;
    auto result = SharePanelServerSdk::startIntermediateServer(options, &server);
    assert(!result.ok());
    assert(result.status == Status::InvalidArgument);

    // a zero client port is rejected.
    options.groupId = 1001;
    options.clientPort = 0;
    result = SharePanelServerSdk::startIntermediateServer(options, &server);
    assert(!result.ok());
    assert(result.status == Status::InvalidArgument);

    // a disabled group database is rejected.
    options.clientPort = 19180;
    options.groupServer.enabled = false;
    result = SharePanelServerSdk::startIntermediateServer(options, &server);
    assert(!result.ok());
    assert(result.status == Status::InvalidArgument);

    // an uplink without a reported client host is rejected.
    options.groupServer.enabled = true;
    options.uplinkEnabled = true;
    options.centerClientHost.clear();
    result = SharePanelServerSdk::startIntermediateServer(options, &server);
    assert(!result.ok());
    assert(result.status == Status::InvalidArgument);

    // promotion mode requires a dispatch token.
    options.centerClientHost = "127.0.0.1";
    options.centerAuthRole.clear();
    result = SharePanelServerSdk::startIntermediateServer(options, &server);
    assert(!result.ok());
    assert(result.status == Status::InvalidArgument);
}

// The intermediate server starts for its group and reports its statistics.
void testIntermediateServerStartsForGroup() {
    Fixture fixture = makeFixture();

    IntermediateServerOptions options;
    options.groupId = fixture.group.groupId;
    options.clientPort = 19181;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = fixture.guard.path();

    IntermediateServerHandle server;
    const auto result =
        SharePanelServerSdk::startIntermediateServer(options, &server);
    assert(result.ok());
    assert(static_cast<bool>(server));

    const auto stats = server.stats();
    assert(stats.groupId == fixture.group.groupId);
    assert(stats.maxClientCount == options.maxClientCount);
    assert(stats.clientCount == 0);
    assert(stats.memberCount == 0);
    assert(stats.uplinkConnected == false);

    assert(server.close().ok());
}

// ---------------------------------------------------------------------------
// End to end check over real TCP connections
// ---------------------------------------------------------------------------

constexpr quint16 kIntermediatePort = 19183;

// The intermediate server admits the members that the upper server
// authenticated and dispatched.
void testIntermediateServerAdmitsDispatchedMember() {
    Fixture fixture = makeFixture();

    IntermediateServerOptions options;
    options.groupId = fixture.group.groupId;
    options.clientPort = kIntermediatePort;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = fixture.guard.path();

    IntermediateServerHandle server;
    assert(SharePanelServerSdk::startIntermediateServer(options, &server).ok());

    // The upper server authenticates the member ...
    assert(authenticateMemberUpstream(fixture.directory, kMemberAccount,
                                     kMemberPassword, kMemberGuid, "Member A"));

    // ... and the client joins the intermediate server without any
    // credentials.
    QTcpSocket member;
    const QJsonObject join =
        joinMember(&member, kIntermediatePort, kMemberGuid, "Member A");
    assert(!join.isEmpty());
    assert(join.value(QStringLiteral("ok")).toBool());
    assert(join.value(QStringLiteral("groupId")).toInt() ==
           static_cast<int>(fixture.group.groupId));
    assert(join.value(QStringLiteral("guid")).toString() ==
           QString::fromLatin1(kMemberGuid));

    waitUntil([&]() { return server.stats().memberCount == 1; }, 2000);
    assert(server.stats().memberCount == 1);

    assert(server.close().ok());
}

// A member that the group server never authenticated is not dispatched and
// therefore not admitted.
void testIntermediateServerRefusesUndispatchedMember() {
    Fixture fixture = makeFixture();

    IntermediateServerOptions options;
    options.groupId = fixture.group.groupId;
    options.clientPort = 19184;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = fixture.guard.path();

    IntermediateServerHandle server;
    assert(SharePanelServerSdk::startIntermediateServer(options, &server).ok());

    QTcpSocket member;
    const QJsonObject join =
        joinMember(&member, options.clientPort, kMemberGuid, "Member A");
    assert(!join.isEmpty());
    assert(!join.value(QStringLiteral("ok")).toBool());
    assert(join.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("not dispatched")));
    assert(server.stats().memberCount == 0);

    assert(server.close().ok());
}

// A member of another group is refused even when its group server
// authenticated it.
void testIntermediateServerRefusesForeignMember() {
    Fixture fixture = makeFixture();

    IntermediateServerOptions options;
    options.groupId = fixture.group.groupId;
    options.clientPort = 19185;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = fixture.guard.path();

    IntermediateServerHandle server;
    assert(SharePanelServerSdk::startIntermediateServer(options, &server).ok());

    assert(authenticateMemberUpstream(fixture.directory, kOutsiderAccount,
                                     kOutsiderPassword, kOutsiderGuid,
                                     "Member B"));

    QTcpSocket outsider;
    const QJsonObject join =
        joinMember(&outsider, options.clientPort, kOutsiderGuid, "Member B");
    assert(!join.isEmpty());
    assert(!join.value(QStringLiteral("ok")).toBool());
    assert(join.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("does not belong to intermediate server group")));
    assert(server.stats().memberCount == 0);

    assert(server.close().ok());
}

// The dispatch token of the group server is verified when it is configured.
void testIntermediateServerVerifiesDispatchToken() {
    Fixture fixture = makeFixture();

    IntermediateServerOptions options;
    options.groupId = fixture.group.groupId;
    options.clientPort = 19186;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = fixture.guard.path();
    options.dispatchToken = "dispatch-secret";

    IntermediateServerHandle server;
    assert(SharePanelServerSdk::startIntermediateServer(options, &server).ok());

    assert(authenticateMemberUpstream(fixture.directory, kMemberAccount,
                                     kMemberPassword, kMemberGuid, "Member A"));

    // A client without the dispatch token is refused.
    QTcpSocket wrong;
    const QJsonObject refused =
        joinMember(&wrong, options.clientPort, kMemberGuid, "Member A");
    assert(!refused.isEmpty());
    assert(!refused.value(QStringLiteral("ok")).toBool());
    assert(refused.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("invalid dispatch token")));

    // The client with the dispatch token of the group server is admitted.
    QTcpSocket member;
    const QJsonObject join = joinMember(&member, options.clientPort,
                                        kMemberGuid, "Member A",
                                        QStringLiteral("dispatch-secret"));
    assert(!join.isEmpty());
    assert(join.value(QStringLiteral("ok")).toBool());

    assert(server.close().ok());
}

// Two members of the served group exchange a message through the
// intermediate server.
void testIntermediateServerForwardsInsideGroup() {
    Fixture fixture = makeFixture();

    IntermediateServerOptions options;
    options.groupId = fixture.group.groupId;
    options.clientPort = 19187;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = fixture.guard.path();

    IntermediateServerHandle server;
    assert(SharePanelServerSdk::startIntermediateServer(options, &server).ok());

    assert(authenticateMemberUpstream(fixture.directory, kMemberAccount,
                                     kMemberPassword, kMemberGuid, "Member A"));
    assert(authenticateMemberUpstream(fixture.directory, kPeerAccount,
                                     kPeerPassword, kPeerGuid, "Member C"));

    QTcpSocket memberA;
    const QJsonObject joinA =
        joinMember(&memberA, options.clientPort, kMemberGuid, "Member A");
    assert(!joinA.isEmpty());
    assert(joinA.value(QStringLiteral("ok")).toBool());

    QTcpSocket memberB;
    const QJsonObject joinB =
        joinMember(&memberB, options.clientPort, kPeerGuid, "Member C");
    assert(!joinB.isEmpty());
    assert(joinB.value(QStringLiteral("ok")).toBool());

    // Member A asks for the members of the intermediate server and must see
    // member C.
    QJsonObject listRequest;
    listRequest.insert(QStringLiteral("kind"), QStringLiteral("group.list.req"));
    listRequest.insert(QStringLiteral("requestId"), 1002);
    listRequest.insert(QStringLiteral("guid"), QString::fromLatin1(kMemberGuid));

    const QJsonObject listResponse =
        exchange(&memberA, listRequest, QStringLiteral("group.list.resp"));
    assert(!listResponse.isEmpty());
    assert(listResponse.value(QStringLiteral("ok")).toBool());
    const QJsonArray clients =
        listResponse.value(QStringLiteral("clients")).toArray();
    assert(clients.size() == 1);
    assert(clients.at(0).toObject().value(QStringLiteral("guid")).toString() ==
           QString::fromLatin1(kPeerGuid));

    // Member A sends a group message that has to reach member C.
    QJsonObject sendRequest;
    sendRequest.insert(QStringLiteral("kind"), QStringLiteral("group.send.req"));
    sendRequest.insert(QStringLiteral("requestId"), 1003);
    sendRequest.insert(QStringLiteral("guid"), QString::fromLatin1(kMemberGuid));
    sendRequest.insert(QStringLiteral("targetGuid"),
                       QString::fromLatin1(kPeerGuid));
    sendRequest.insert(QStringLiteral("payload"),
                       QString::fromLatin1(QByteArray("hello-b").toBase64()));

    const QJsonObject sendResponse =
        exchange(&memberA, sendRequest, QStringLiteral("group.send.resp"));
    assert(!sendResponse.isEmpty());
    assert(sendResponse.value(QStringLiteral("ok")).toBool());

    // Member C must receive the delivered frame.
    const QJsonObject delivered =
        readControl(&memberB, QStringLiteral("group.deliver"), 3000);
    assert(!delivered.isEmpty());
    assert(delivered.value(QStringLiteral("targetGuid")).toString() ==
           QString::fromLatin1(kPeerGuid));
    const QByteArray payload = QByteArray::fromBase64(
        delivered.value(QStringLiteral("payload")).toString().toLatin1());
    assert(payload == QByteArray("hello-b"));

    waitUntil([&]() { return server.stats().groupDeliveries >= 1; }, 2000);
    assert(server.stats().groupDeliveries >= 1);
    assert(server.stats().groupDeliveryFailures == 0);

    // A target of another group is refused when no cross group uplink is
    // installed: the intermediate server only knows its own members.
    QJsonObject crossRequest;
    crossRequest.insert(QStringLiteral("kind"), QStringLiteral("group.send.req"));
    crossRequest.insert(QStringLiteral("requestId"), 1004);
    crossRequest.insert(QStringLiteral("guid"), QString::fromLatin1(kMemberGuid));
    crossRequest.insert(QStringLiteral("targetGuid"),
                        QString::fromLatin1(kOutsiderGuid));
    crossRequest.insert(QStringLiteral("payload"),
                        QString::fromLatin1(QByteArray("nope").toBase64()));

    const QJsonObject crossResponse =
        exchange(&memberA, crossRequest, QStringLiteral("group.send.resp"));
    assert(!crossResponse.isEmpty());
    assert(!crossResponse.value(QStringLiteral("ok")).toBool());
    assert(crossResponse.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("cross group forwarding is not available")));

    assert(server.close().ok());
}

// ---------------------------------------------------------------------------
// G2: cross group uplink
// ---------------------------------------------------------------------------

// A stand in for the central server: it accepts the uplink connection of the
// intermediate server, authenticates it and answers the publish requests.
class FakeCenterServer final : public QObject {
public:
    struct Publish {
        std::uint64_t requestId = 0;
        std::string guid;
        std::string exchange;
        std::string payloadType;
        std::string selector;
        std::uint32_t sourceGroupId = 0;
        std::string payload;
    };

    FakeCenterServer() : server_(new QTcpServer(this)) {
        connect(server_, &QTcpServer::newConnection, this,
                [this]() { onNewConnection(); });
    }

    bool listen(quint16 port) {
        return server_->listen(QHostAddress::LocalHost, port);
    }

    quint16 port() const { return server_->serverPort(); }

    std::vector<Publish> publishes;
    std::string authAccount;
    std::string authGuid;
    std::string authName;
    bool authRolePresent = false;
    std::string authRole;
    std::string authClientHost;
    quint16 authClientPort = 0;
    std::string authDispatchToken;
    bool authOk = true;
    bool publishOk = true;
    std::string publishMessageId = "ex-test-0001";
    std::uint32_t onlineTargets = 2;
    std::uint32_t delivered = 2;
    // When set, a publish request is followed by a deliver frame, simulating
    // the center forwarding the message to the target group server.
    bool autoDeliver = false;
    std::uint32_t deliverTargetGroupId = 0;

private:
    void onNewConnection() {
        while (server_->hasPendingConnections()) {
            QTcpSocket* socket = server_->nextPendingConnection();
            buffers_.emplace(socket, QByteArray());
            connect(socket, &QTcpSocket::readyRead, this,
                    [this, socket]() { onReadyRead(socket); });
            connect(socket, &QTcpSocket::disconnected, this,
                    [this, socket]() { onDisconnected(socket); });
        }
    }

    void onReadyRead(QTcpSocket* socket) {
        auto& buffer = buffers_[socket];
        buffer.append(socket->readAll());
        while (buffer.size() >= 4) {
            const auto* raw =
                reinterpret_cast<const quint8*>(buffer.constData());
            const quint32 length =
                (static_cast<quint32>(raw[0]) << 24) |
                (static_cast<quint32>(raw[1]) << 16) |
                (static_cast<quint32>(raw[2]) << 8) |
                static_cast<quint32>(raw[3]);
            if (buffer.size() < 4 + static_cast<int>(length)) {
                break;
            }
            const QByteArray body = buffer.mid(4, static_cast<int>(length));
            buffer.remove(0, 4 + static_cast<int>(length));
            handleFrame(socket, body);
        }
    }

    void handleFrame(QTcpSocket* socket, const QByteArray& body) {
        const Bytes bytes = qByteArrayToBytes(body);
        if (!isGroupControl(bytes)) {
            return;
        }
        QJsonObject value;
        if (!decodeGroupControl(bytes, &value)) {
            return;
        }
        const auto kind = value.value(QStringLiteral("kind")).toString();
        const auto requestId =
            value.value(QStringLiteral("requestId")).toVariant().toULongLong();

        if (kind == QLatin1String("group.auth.req")) {
            authAccount =
                value.value(QStringLiteral("account")).toString().toStdString();
            authGuid =
                value.value(QStringLiteral("guid")).toString().toStdString();
            authName =
                value.value(QStringLiteral("name")).toString().toStdString();
            authRolePresent = value.contains(QStringLiteral("role"));
            authRole =
                value.value(QStringLiteral("role")).toString().toStdString();
            authClientHost = value.value(QStringLiteral("clientHost"))
                                 .toString()
                                 .toStdString();
            authClientPort = static_cast<quint16>(
                value.value(QStringLiteral("clientPort")).toVariant().toUInt());
            authDispatchToken = value.value(QStringLiteral("dispatchToken"))
                                    .toString()
                                    .toStdString();

            QJsonObject response;
            response.insert(QStringLiteral("kind"),
                            QStringLiteral("group.auth.resp"));
            response.insert(QStringLiteral("requestId"),
                            static_cast<qint64>(requestId));
            response.insert(QStringLiteral("ok"), authOk);
            response.insert(QStringLiteral("error"),
                            authOk ? QString()
                                   : QStringLiteral("invalid intermediate credentials"));
            if (authOk) {
                response.insert(QStringLiteral("groupId"), 1);
            }
            send(socket, response);
            return;
        }

        if (kind == QLatin1String("group.exchange.publish.req")) {
            Publish publish;
            publish.requestId = requestId;
            publish.guid =
                value.value(QStringLiteral("guid")).toString().toStdString();
            publish.exchange =
                value.value(QStringLiteral("exchange")).toString().toStdString();
            publish.payloadType = value.value(QStringLiteral("payloadType"))
                                      .toString()
                                      .toStdString();
            publish.selector =
                value.value(QStringLiteral("selector")).toString().toStdString();
            publish.sourceGroupId = static_cast<std::uint32_t>(
                value.value(QStringLiteral("sourceGroupId")).toVariant().toUInt());
            publish.payload =
                value.value(QStringLiteral("payload")).toString().toStdString();
            publishes.push_back(publish);

            QJsonObject response;
            response.insert(QStringLiteral("kind"),
                            QStringLiteral("group.exchange.publish.resp"));
            response.insert(QStringLiteral("requestId"),
                            static_cast<qint64>(requestId));
            response.insert(QStringLiteral("ok"), publishOk);
            response.insert(QStringLiteral("messageId"),
                            QString::fromStdString(publishMessageId));
            response.insert(QStringLiteral("onlineTargets"),
                            static_cast<int>(onlineTargets));
            response.insert(QStringLiteral("delivered"),
                            static_cast<int>(delivered));
            response.insert(
                QStringLiteral("error"),
                publishOk ? QString()
                          : QStringLiteral("exchange hub rejected the message"));
            send(socket, response);

            if (autoDeliver) {
                QJsonObject deliver;
                deliver.insert(QStringLiteral("kind"),
                               QStringLiteral("group.exchange.deliver"));
                deliver.insert(QStringLiteral("messageId"),
                               QStringLiteral("ex-deliver-0001"));
                deliver.insert(QStringLiteral("exchange"),
                               QString::fromStdString(publish.exchange));
                deliver.insert(QStringLiteral("payloadType"),
                               QString::fromStdString(publish.payloadType));
                deliver.insert(QStringLiteral("selector"),
                               QString::fromStdString(publish.selector));
                deliver.insert(QStringLiteral("sourceGroupId"),
                               static_cast<int>(publish.sourceGroupId));
                deliver.insert(QStringLiteral("targetGroupId"),
                               static_cast<int>(deliverTargetGroupId));
                deliver.insert(QStringLiteral("payload"),
                               QString::fromStdString(publish.payload));
                QTimer::singleShot(30, this,
                                   [this, socket, deliver]() {
                                       send(socket, deliver);
                                   });
            }
            return;
        }
    }

    void send(QTcpSocket* socket, const QJsonObject& value) {
        Bytes wire;
        if (!encodeGroupControl(value, &wire)) {
            return;
        }
        socket->write(TcpFrame::encode(bytesToQByteArray(wire)));
        socket->flush();
    }

    void onDisconnected(QTcpSocket* socket) {
        buffers_.erase(socket);
        socket->deleteLater();
    }

    QTcpServer* server_ = nullptr;
    std::unordered_map<QTcpSocket*, QByteArray> buffers_;
};

// Creates a group with a single member inside the given database.
struct MemberGroup {
    std::shared_ptr<GroupDirectory> directory;
    GroupInfo group;
};

MemberGroup makeMemberGroup(const std::string& dbPath) {
    MemberGroup out;
    std::string error;
    out.directory = GroupDirectory::open(dbPath, &error);
    assert(out.directory);
    assert(out.directory->verifySuperAdmin("admin", "admin", &error));
    assert(out.directory->createGroup("admin", "admin", "gw-team", "pw",
                                      "GW Team", 0, &out.group, &error, 0));
    ClientAccountInfo member;
    assert(out.directory->createClientAccount(
        "admin", "admin", kMemberAccount, kMemberGuid, out.group.groupId,
        kMemberPassword, "Member A", &member, &error, 0, true));
    return out;
}

// Builds a `group.exchange.publish.req` of a member.
QJsonObject publishRequest(std::uint64_t requestId,
                           const QString& exchange,
                           const QString& payloadType,
                           const QString& selector,
                           const QByteArray& payload,
                           std::uint32_t targetGroupId = 9999) {
    QJsonObject request;
    request.insert(QStringLiteral("kind"),
                   QStringLiteral("group.exchange.publish.req"));
    request.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
    request.insert(QStringLiteral("exchange"), exchange);
    request.insert(QStringLiteral("payloadType"), payloadType);
    request.insert(QStringLiteral("selector"), selector);
    request.insert(QStringLiteral("targetGroupId"),
                   static_cast<int>(targetGroupId));
    request.insert(QStringLiteral("payload"),
                   QString::fromLatin1(payload.toBase64()));
    return request;
}

// A member of the served group publishes to the central server and receives
// the answer of the center synchronously.
void testIntermediateServerUplinkPublishesToCenter() {
    TempDbGuard guard{"sharepanel_intermediate_g2"};
    const MemberGroup account = makeMemberGroup(guard.path());
    assert(authenticateMemberUpstream(account.directory, kMemberAccount,
                                     kMemberPassword, kMemberGuid, "Member A"));

    FakeCenterServer center;
    assert(center.listen(0));
    assert(center.port() != 0);

    IntermediateServerOptions options;
    options.groupId = account.group.groupId;
    options.clientPort = 19190;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = guard.path();
    options.uplinkEnabled = true;
    options.centerHost = "127.0.0.1";
    options.centerPort = center.port();
    options.centerAccount = "gw-account";
    options.centerPassword = "gw-password";
    options.centerGuid = "intermediate-guid-1001";
    options.uplinkResponseTimeoutMs = 3000;

    IntermediateExchangeChannelOptions channel;
    channel.exchangeId = "g1.to.g2.alerts";
    channel.allowedTypes = {"alarm.v1"};
    channel.defaultSelector = "all_online";
    channel.rateLimitPerMin = 60;
    options.exchangeChannels.push_back(channel);

    IntermediateServerHandle server;
    const auto started =
        SharePanelServerSdk::startIntermediateServer(options, &server);
    assert(started.ok());

    // The intermediate server authenticates towards the center with its own
    // identity.
    waitUntil([&]() { return server.stats().uplinkConnected; }, 5000);
    assert(server.stats().uplinkConnected);
    assert(center.authAccount == "gw-account");
    assert(center.authGuid == "intermediate-guid-1001");
    assert(center.authRolePresent);
    assert(center.authRole == "group_server");
    assert(center.authClientHost == "127.0.0.1");
    assert(center.authClientPort == options.clientPort);

    QTcpSocket member;
    const QJsonObject join =
        joinMember(&member, options.clientPort, kMemberGuid, "Member A");
    assert(!join.isEmpty());
    assert(join.value(QStringLiteral("ok")).toBool());

    // The member publishes into the exchange channel.
    const QJsonObject response =
        exchange(&member,
                 publishRequest(5001, QStringLiteral("g1.to.g2.alerts"),
                                QStringLiteral("alarm.v1"),
                                QStringLiteral("all_online"),
                                QByteArray("alarm-1")),
                 QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!response.isEmpty());
    assert(response.value(QStringLiteral("ok")).toBool());
    assert(response.value(QStringLiteral("requestId")).toInt() == 5001);
    assert(response.value(QStringLiteral("messageId")).toString() ==
           QStringLiteral("ex-test-0001"));
    assert(response.value(QStringLiteral("onlineTargets")).toInt() == 2);
    assert(response.value(QStringLiteral("delivered")).toInt() == 2);

    // The center received the uplink; the identity fields are filled in by
    // the intermediate server and not by the member.
    waitUntil([&]() { return center.publishes.size() == 1; }, 3000);
    assert(center.publishes.size() == 1);
    const auto& received = center.publishes.front();
    assert(received.exchange == "g1.to.g2.alerts");
    assert(received.payloadType == "alarm.v1");
    assert(received.selector == "all_online");
    assert(received.sourceGroupId == account.group.groupId);
    assert(received.guid == "intermediate-guid-1001");
    assert(QByteArray::fromBase64(received.payload.c_str()) ==
           QByteArray("alarm-1"));

    waitUntil([&]() { return server.stats().uplinkPublished >= 1; }, 2000);
    assert(server.stats().uplinkPublished >= 1);
    assert(server.stats().uplinkAccepted >= 1);
    assert(server.stats().uplinkRejected == 0);

    assert(server.close().ok());
}

// Management-platform embedding uses the business role and group_servers
// binding instead of the explicit group_server whitelist. The uplink must
// omit `role` but still report the ingress address and dispatch token.
void testIntermediateServerUplinkUsesManagementPromotionAuth() {
    TempDbGuard guard{"sharepanel_intermediate_promotion"};
    const MemberGroup account = makeMemberGroup(guard.path());

    FakeCenterServer center;
    assert(center.listen(0));

    IntermediateServerOptions options;
    options.groupId = account.group.groupId;
    options.clientPort = 19192;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = guard.path();
    options.uplinkEnabled = true;
    options.centerHost = "127.0.0.1";
    options.centerPort = center.port();
    options.centerAccount = "web-gateway";
    options.centerPassword = "secret";
    options.centerGuid = "smoke-web-proxy";
    options.centerClientHost = "gateway.example.com";
    options.dispatchToken = "promotion-token";
    options.centerAuthRole.clear();

    IntermediateServerHandle server;
    const auto started =
        SharePanelServerSdk::startIntermediateServer(options, &server);
    assert(started.ok());

    waitUntil([&]() { return server.stats().uplinkConnected; }, 5000);
    assert(server.stats().uplinkConnected);
    assert(!center.authRolePresent);
    assert(center.authRole.empty());
    assert(center.authClientHost == "gateway.example.com");
    assert(center.authClientPort == options.clientPort);
    assert(center.authDispatchToken == "promotion-token");

    assert(server.close().ok());
}

// The intermediate server refuses the requests that do not match the channel
// policy.
void testIntermediateServerUplinkRejectsInvalidRequests() {
    TempDbGuard guard{"sharepanel_intermediate_g2_reject"};
    const MemberGroup account = makeMemberGroup(guard.path());
    assert(authenticateMemberUpstream(account.directory, kMemberAccount,
                                     kMemberPassword, kMemberGuid, "Member A"));

    FakeCenterServer center;
    assert(center.listen(0));

    IntermediateServerOptions options;
    options.groupId = account.group.groupId;
    options.clientPort = 19191;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = guard.path();
    options.uplinkEnabled = true;
    options.centerHost = "127.0.0.1";
    options.centerPort = center.port();
    options.centerAccount = "gw-account";
    options.centerPassword = "gw-password";

    IntermediateExchangeChannelOptions channel;
    channel.exchangeId = "g1.to.g2.alerts";
    channel.allowedTypes = {"alarm.v1"};
    channel.maxPayloadBytes = 64;
    channel.defaultSelector = "primary";
    channel.rateLimitPerMin = 60;
    options.exchangeChannels.push_back(channel);

    IntermediateServerHandle server;
    assert(SharePanelServerSdk::startIntermediateServer(options, &server).ok());
    waitUntil([&]() { return server.stats().uplinkConnected; }, 5000);
    assert(server.stats().uplinkConnected);

    QTcpSocket member;
    const QJsonObject join =
        joinMember(&member, options.clientPort, kMemberGuid, "Member A");
    assert(!join.isEmpty());
    assert(join.value(QStringLiteral("ok")).toBool());

    // An unknown channel is refused without leaking anything about the other
    // groups of the center.
    QJsonObject response =
        exchange(&member,
                 publishRequest(6001, QStringLiteral("unknown.channel"),
                                QStringLiteral("alarm.v1"),
                                QStringLiteral("all_online"),
                                QByteArray("alarm-1")),
                 QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!response.isEmpty());
    assert(!response.value(QStringLiteral("ok")).toBool());
    assert(response.value(QStringLiteral("reason")).toString() ==
           QStringLiteral("unknown_channel"));
    assert(response.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("not available")));

    // A payload type that the channel does not accept is refused.
    response =
        exchange(&member,
                 publishRequest(6002, QStringLiteral("g1.to.g2.alerts"),
                                QStringLiteral("other.v1"),
                                QStringLiteral("all_online"),
                                QByteArray("alarm-1")),
                 QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!response.isEmpty());
    assert(!response.value(QStringLiteral("ok")).toBool());
    assert(response.value(QStringLiteral("reason")).toString() ==
           QStringLiteral("type_not_allowed"));

    // A selector outside of the whitelist is refused.
    response =
        exchange(&member,
                 publishRequest(6003, QStringLiteral("g1.to.g2.alerts"),
                                QStringLiteral("alarm.v1"),
                                QStringLiteral("target-group-42"),
                                QByteArray("alarm-1")),
                 QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!response.isEmpty());
    assert(!response.value(QStringLiteral("ok")).toBool());
    assert(response.value(QStringLiteral("reason")).toString() ==
           QStringLiteral("selector_not_allowed"));

    // A payload larger than the limit of the channel is refused.
    response =
        exchange(&member,
                 publishRequest(6004, QStringLiteral("g1.to.g2.alerts"),
                                QStringLiteral("alarm.v1"),
                                QStringLiteral("all_online"),
                                QByteArray(256, 'x')),
                 QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!response.isEmpty());
    assert(!response.value(QStringLiteral("ok")).toBool());
    assert(response.value(QStringLiteral("reason")).toString() ==
           QStringLiteral("payload_too_large"));

    // An empty payload type is refused.
    response =
        exchange(&member,
                 publishRequest(6005, QStringLiteral("g1.to.g2.alerts"),
                                QString(), QStringLiteral("all_online"),
                                QByteArray("alarm-1")),
                 QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!response.isEmpty());
    assert(!response.value(QStringLiteral("ok")).toBool());
    assert(response.value(QStringLiteral("reason")).toString() ==
           QStringLiteral("invalid_request"));

    // None of the rejected requests reached the center.
    assert(center.publishes.empty());
    assert(server.stats().uplinkRejected >= 5);
    assert(server.stats().uplinkPublished == 0);
    assert(server.stats().uplinkInvalid >= 1);

    assert(server.close().ok());
}

// The rate limit of the channel is enforced by a token bucket.
void testIntermediateServerUplinkEnforcesRateLimit() {
    TempDbGuard guard{"sharepanel_intermediate_g2_rate"};
    const MemberGroup account = makeMemberGroup(guard.path());
    assert(authenticateMemberUpstream(account.directory, kMemberAccount,
                                     kMemberPassword, kMemberGuid, "Member A"));

    FakeCenterServer center;
    assert(center.listen(0));

    IntermediateServerOptions options;
    options.groupId = account.group.groupId;
    options.clientPort = 19192;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = guard.path();
    options.uplinkEnabled = true;
    options.centerHost = "127.0.0.1";
    options.centerPort = center.port();
    options.centerAccount = "gw-account";
    options.centerPassword = "gw-password";

    IntermediateExchangeChannelOptions channel;
    channel.exchangeId = "g1.to.g2.rate";
    channel.allowedTypes = {"alarm.v1"};
    channel.rateLimitPerMin = 1;
    options.exchangeChannels.push_back(channel);

    IntermediateServerHandle server;
    assert(SharePanelServerSdk::startIntermediateServer(options, &server).ok());
    waitUntil([&]() { return server.stats().uplinkConnected; }, 5000);
    assert(server.stats().uplinkConnected);

    QTcpSocket member;
    const QJsonObject join =
        joinMember(&member, options.clientPort, kMemberGuid, "Member A");
    assert(!join.isEmpty());
    assert(join.value(QStringLiteral("ok")).toBool());

    // The first message fits into the bucket ...
    QJsonObject response =
        exchange(&member,
                 publishRequest(7001, QStringLiteral("g1.to.g2.rate"),
                                QStringLiteral("alarm.v1"),
                                QStringLiteral("all_online"),
                                QByteArray("alarm-1")),
                 QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!response.isEmpty());
    assert(response.value(QStringLiteral("ok")).toBool());

    // ... the second one is refused by the rate limit.
    response =
        exchange(&member,
                 publishRequest(7002, QStringLiteral("g1.to.g2.rate"),
                                QStringLiteral("alarm.v1"),
                                QStringLiteral("all_online"),
                                QByteArray("alarm-2")),
                 QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!response.isEmpty());
    assert(!response.value(QStringLiteral("ok")).toBool());
    assert(response.value(QStringLiteral("reason")).toString() ==
           QStringLiteral("rate_limited"));

    assert(center.publishes.size() == 1);
    assert(server.stats().uplinkRateLimited >= 1);
    assert(server.stats().uplinkPublished == 1);

    assert(server.close().ok());
}

// An intermediate server without uplink refuses the exchange requests
// explicitly, and a connection that did not join may not use the uplink.
void testIntermediateServerWithoutUplinkIsRefused() {
    TempDbGuard guard{"sharepanel_intermediate_g2_off"};
    const MemberGroup account = makeMemberGroup(guard.path());
    assert(authenticateMemberUpstream(account.directory, kMemberAccount,
                                     kMemberPassword, kMemberGuid, "Member A"));

    IntermediateServerOptions options;
    options.groupId = account.group.groupId;
    options.clientPort = 19193;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = guard.path();
    options.uplinkEnabled = false;

    IntermediateServerHandle server;
    assert(SharePanelServerSdk::startIntermediateServer(options, &server).ok());
    assert(server.stats().uplinkConnected == false);

    QTcpSocket member;
    const QJsonObject join =
        joinMember(&member, options.clientPort, kMemberGuid, "Member A");
    assert(!join.isEmpty());
    assert(join.value(QStringLiteral("ok")).toBool());

    const QJsonObject response =
        exchange(&member,
                 publishRequest(8001, QStringLiteral("g1.to.g2.alerts"),
                                QStringLiteral("alarm.v1"),
                                QStringLiteral("all_online"),
                                QByteArray("alarm-1")),
                 QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!response.isEmpty());
    assert(!response.value(QStringLiteral("ok")).toBool());
    assert(response.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("cross group uplink is disabled")));

    // A connection that never joined is refused as well.
    QTcpSocket anonymous;
    anonymous.connectToHost(QHostAddress::LocalHost, options.clientPort);
    assert(anonymous.waitForConnected(2000));
    const QJsonObject anonymousResponse =
        exchange(&anonymous,
                 publishRequest(8002, QStringLiteral("g1.to.g2.alerts"),
                                QStringLiteral("alarm.v1"),
                                QStringLiteral("all_online"),
                                QByteArray("alarm-1")),
                 QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!anonymousResponse.isEmpty());
    assert(!anonymousResponse.value(QStringLiteral("ok")).toBool());
    assert(anonymousResponse.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("not authenticated")));

    assert(server.close().ok());
}

// Builds an auth request/response pair for the central router.
std::pair<Bytes, Bytes> authFrames(const QString& account,
                                   std::uint32_t groupId,
                                   bool ok) {
    QJsonObject request;
    request.insert(QStringLiteral("kind"), QStringLiteral("group.auth.req"));
    request.insert(QStringLiteral("account"), account);
    Bytes requestWire;
    assert(encodeGroupControl(request, &requestWire));

    QJsonObject response;
    response.insert(QStringLiteral("kind"), QStringLiteral("group.auth.resp"));
    response.insert(QStringLiteral("ok"), ok);
    response.insert(QStringLiteral("groupId"), static_cast<int>(groupId));
    Bytes responseWire;
    assert(encodeGroupControl(response, &responseWire));
    return {requestWire, responseWire};
}

// The auth frames of a group server carry the address the members have to
// connect to.
std::pair<Bytes, Bytes> groupServerAuthFrames(const QString& account,
                                              std::uint32_t groupId,
                                              const QString& host,
                                              std::uint16_t port) {
    QJsonObject request;
    request.insert(QStringLiteral("kind"), QStringLiteral("group.auth.req"));
    request.insert(QStringLiteral("account"), account);
    request.insert(QStringLiteral("role"), QStringLiteral("group_server"));
    request.insert(QStringLiteral("clientHost"), host);
    request.insert(QStringLiteral("clientPort"), static_cast<int>(port));
    request.insert(QStringLiteral("dispatchToken"),
                  QStringLiteral("token-") + account);
    Bytes requestWire;
    assert(encodeGroupControl(request, &requestWire));

    QJsonObject response;
    response.insert(QStringLiteral("kind"), QStringLiteral("group.auth.resp"));
    response.insert(QStringLiteral("ok"), true);
    response.insert(QStringLiteral("groupId"), static_cast<int>(groupId));
    Bytes responseWire;
    assert(encodeGroupControl(response, &responseWire));
    return {requestWire, responseWire};
}

// The frame a member sends when a group server cannot be used.
Bytes groupServerReportFrame(const QString& reason,
                             const QString& host,
                             std::uint16_t port) {
    QJsonObject report;
    report.insert(QStringLiteral("kind"), QStringLiteral("group.server.report"));
    report.insert(QStringLiteral("requestId"), 7);
    report.insert(QStringLiteral("guid"), QStringLiteral("guid-member"));
    report.insert(QStringLiteral("reason"), reason);
    report.insert(QStringLiteral("host"), host);
    report.insert(QStringLiteral("port"), static_cast<int>(port));
    Bytes wire;
    assert(encodeGroupControl(report, &wire));
    return wire;
}

// The frame a member sends when a group server cannot be used. The member
// also names the group it belongs to: the instance may be gone by then, so
// the upper server cannot look the group up in the registry of the running
// instances any more.
Bytes groupServerReportFrameForGroup(const QString& reason,
                                     const QString& host,
                                     std::uint16_t port,
                                     std::uint32_t groupId) {
    QJsonObject report;
    report.insert(QStringLiteral("kind"), QStringLiteral("group.server.report"));
    report.insert(QStringLiteral("requestId"), 7);
    report.insert(QStringLiteral("guid"), QStringLiteral("guid-member"));
    report.insert(QStringLiteral("reason"), reason);
    report.insert(QStringLiteral("host"), host);
    report.insert(QStringLiteral("port"), static_cast<int>(port));
    report.insert(QStringLiteral("groupId"), static_cast<int>(groupId));
    Bytes wire;
    assert(encodeGroupControl(report, &wire));
    return wire;
}

// The frame a group server sends when it goes offline on purpose.
Bytes groupServerOfflineFrame() {
    QJsonObject offline;
    offline.insert(QStringLiteral("kind"),
                   QStringLiteral("group.server.offline"));
    offline.insert(QStringLiteral("requestId"), 8);
    offline.insert(QStringLiteral("guid"), QStringLiteral("guid-gs-a"));
    Bytes wire;
    assert(encodeGroupControl(offline, &wire));
    return wire;
}

// A group server announces that it goes offline on purpose. The upper server
// stops dispatching new members to it at once, and the group is dispatchable
// again as soon as an instance registers itself again.
void testCenterDrainsGroupServerOnPlannedShutdown() {
    sc::intermediate::CenterExchangeRouter router;
    router.setGroupServerAccounts({"gs-a"});

    auto frames = groupServerAuthFrames(QStringLiteral("gs-a"), 1001,
                                       QStringLiteral("127.0.0.1"), 19101);
    assert(router.registerFromAuth(11, frames.first, frames.second));
    assert(router.hasGroupServer(1001));

    Bytes response;
    QJsonObject reply;

    // A member cannot drain a group server: only the instance itself may
    // announce its own shutdown.
    assert(router.handleGroupServerOffline(55, groupServerOfflineFrame(),
                                           &response));
    assert(decodeGroupControl(response, &reply));
    assert(!reply.value(QStringLiteral("ok")).toBool());
    assert(router.hasGroupServer(1001));
    assert(router.stats().instancesDrained == 0);

    // The instance announces its shutdown.
    assert(router.handleGroupServerOffline(11, groupServerOfflineFrame(),
                                           &response));
    assert(decodeGroupControl(response, &reply));
    assert(reply.value(QStringLiteral("ok")).toBool());
    assert(reply.value(QStringLiteral("kind")).toString() ==
           QStringLiteral("group.server.offline.resp"));

    // The group server is not dispatched any more.
    sc::intermediate::CenterExchangeRouter::GroupServerInfo info;
    assert(!router.groupServerInfo(1001, &info));
    assert(!router.hasGroupServer(1001));
    assert(!router.isDegraded(1001));
    assert(router.stats().offlineReceived == 2);
    assert(router.stats().instancesDrained == 1);

    // A new instance of the group registers itself again: the group is
    // dispatchable again.
    auto restarted = groupServerAuthFrames(QStringLiteral("gs-a"), 1001,
                                           QStringLiteral("127.0.0.1"), 19101);
    assert(router.registerFromAuth(12, restarted.first, restarted.second));
    assert(router.groupServerInfo(1001, &info));
    assert(info.port == 19101);
    assert(router.hasGroupServer(1001));
}

// A member reports that a group server stopped serving. The upper server
// stops dispatching new members to it until it works again.
void testCenterMarksReportedGroupServerUnavailable() {
    sc::intermediate::CenterExchangeRouter router;
    router.setGroupServerAccounts({"gs-a"});

    auto frames = groupServerAuthFrames(QStringLiteral("gs-a"), 1001,
                                       QStringLiteral("127.0.0.1"), 19101);
    assert(router.registerFromAuth(11, frames.first, frames.second));

    sc::intermediate::CenterExchangeRouter::GroupServerInfo info;
    assert(router.groupServerInfo(1001, &info));
    assert(info.port == 19101);
    assert(!router.isDegraded(1001));

    Bytes response;
    QJsonObject reply;

    // A report of a connection that never authenticated is refused: otherwise
    // anybody could keep the members of a group away from their group server.
    assert(router.handleGroupServerReport(
        99, groupServerReportFrame(QStringLiteral("unresponsive"),
                                    QStringLiteral("127.0.0.1"), 19101),
        &response));
    assert(decodeGroupControl(response, &reply));
    assert(!reply.value(QStringLiteral("ok")).toBool());
    assert(router.groupServerInfo(1001, &info));
    assert(!router.isDegraded(1001));
    assert(router.stats().reportsReceived == 0);

    // An authenticated member reports the instance as unusable.
    router.rememberClient(55, 1001);
    assert(router.handleGroupServerReport(
        55, groupServerReportFrame(QStringLiteral("unresponsive"),
                                   QStringLiteral("127.0.0.1"), 19101),
        &response));
    assert(decodeGroupControl(response, &reply));
    assert(reply.value(QStringLiteral("ok")).toBool());
    assert(reply.value(QStringLiteral("kind")).toString() ==
           QStringLiteral("group.server.report.resp"));

    // The group server does not receive new members any more.
    assert(!router.groupServerInfo(1001, &info));
    assert(!router.hasGroupServer(1001));
    assert(router.isDegraded(1001));
    assert(router.stats().reportsReceived == 1);
    assert(router.stats().instancesDegraded == 1);

    // The instance works again.
    assert(router.handleGroupServerReport(
        55, groupServerReportFrame(QStringLiteral("available"),
                                   QStringLiteral("127.0.0.1"), 19101),
        &response));
    assert(decodeGroupControl(response, &reply));
    assert(reply.value(QStringLiteral("ok")).toBool());
    assert(router.groupServerInfo(1001, &info));
    assert(info.port == 19101);
    assert(router.hasGroupServer(1001));
    assert(!router.isDegraded(1001));
    assert(router.stats().reportsReceived == 2);
}

// A member names the group it belongs to when it reports that the group
// server cannot be used. The instance may be gone by then, so the upper
// server has to attribute the report with the group of the member and not
// with the address of the instance.
void testCenterAttributesReportByGroupId() {
    sc::intermediate::CenterExchangeRouter router;
    router.setGroupServerAccounts({"gs-a", "gs-b", "gs-c"});

    auto first = groupServerAuthFrames(QStringLiteral("gs-a"), 1001,
                                       QStringLiteral("127.0.0.1"), 19101);
    assert(router.registerFromAuth(11, first.first, first.second));
    auto second = groupServerAuthFrames(QStringLiteral("gs-b"), 1002,
                                        QStringLiteral("127.0.0.1"), 19102);
    assert(router.registerFromAuth(12, second.first, second.second));
    auto third = groupServerAuthFrames(QStringLiteral("gs-c"), 1003,
                                       QStringLiteral("127.0.0.1"), 19103);
    assert(router.registerFromAuth(13, third.first, third.second));

    router.rememberClient(55, 1001);
    router.rememberClient(66, 1002);

    Bytes response;
    QJsonObject reply;

    // The instance of the group dies: its registration is gone.
    router.unregisterConnection(11);

    // The member reports with the group it belongs to: the group is marked
    // even though the instance is not known any more.
    assert(router.handleGroupServerReport(
        55, groupServerReportFrameForGroup(QStringLiteral("unreachable"),
                                           QStringLiteral("127.0.0.1"), 19101,
                                           1001),
        &response));
    assert(decodeGroupControl(response, &reply));
    assert(reply.value(QStringLiteral("ok")).toBool());
    assert(router.isDegraded(1001));
    assert(router.stats().instancesDegraded == 1);

    // A member of another group cannot mark a group it does not belong to.
    assert(router.handleGroupServerReport(
        66, groupServerReportFrameForGroup(QStringLiteral("unreachable"),
                                           QStringLiteral("127.0.0.1"), 19103,
                                           1003),
        &response));
    assert(decodeGroupControl(response, &reply));
    assert(reply.value(QStringLiteral("ok")).toBool());
    assert(!router.isDegraded(1003));
    assert(router.stats().instancesDegraded == 1);

    // The address of another group does not help a member either.
    assert(router.handleGroupServerReport(
        66, groupServerReportFrame(QStringLiteral("unreachable"),
                                   QStringLiteral("127.0.0.1"), 19103),
        &response));
    assert(decodeGroupControl(response, &reply));
    assert(reply.value(QStringLiteral("ok")).toBool());
    assert(!router.isDegraded(1003));
    assert(router.stats().instancesDegraded == 1);
}

// A group that was reported as unusable does not get new members. The member
// that was dispatched to the instance before may come back: it needs the
// address, otherwise it could never tell the upper server that the instance
// works again.
void testCenterLetsReportedMemberComeBack() {
    sc::intermediate::CenterExchangeRouter router;
    router.setGroupServerAccounts({"gs-a"});

    auto frames = groupServerAuthFrames(QStringLiteral("gs-a"), 1001,
                                       QStringLiteral("127.0.0.1"), 19101);
    assert(router.registerFromAuth(11, frames.first, frames.second));

    sc::intermediate::CenterExchangeRouter::GroupServerInfo info;
    assert(router.groupServerInfo(1001, &info));
    assert(info.port == 19101);

    router.rememberClient(55, 1001);
    Bytes response;
    QJsonObject reply;
    assert(router.handleGroupServerReport(
        55, groupServerReportFrame(QStringLiteral("unresponsive"),
                                   QStringLiteral("127.0.0.1"), 19101),
        &response));
    assert(decodeGroupControl(response, &reply));
    assert(reply.value(QStringLiteral("ok")).toBool());
    assert(router.isDegraded(1001));

    // New members get no address.
    assert(!router.groupServerInfo(1001, &info));

    // The member that comes back gets it.
    assert(router.groupServerInfo(1001, &info, true));
    assert(info.port == 19101);
    assert(info.host == "127.0.0.1");

    // The dispatch token proves that a member belongs to the group.
    assert(router.dispatchTokenMatches(1001, "token-gs-a"));
    assert(!router.dispatchTokenMatches(1001, "token-other"));
    assert(!router.dispatchTokenMatches(1002, "token-gs-a"));
    assert(!router.dispatchTokenMatches(1001, ""));

    // The connection that already authenticated for the group counts as well.
    assert(router.isReturningMember(55, 1001));
    assert(!router.isReturningMember(56, 1001));
    assert(!router.isReturningMember(55, 1002));
}

// The upper server routes a cross group message to the single group server
// registered for the target group.
void testCenterExchangeRouterRoutesByGroupId() {
    sc::intermediate::CenterExchangeRouter router;
    router.setGroupServerAccounts({"gs-a", "gs-b"});

    auto first = authFrames(QStringLiteral("gs-a"), 1001, true);
    auto second = authFrames(QStringLiteral("gs-b"), 1002, true);
    assert(router.registerFromAuth(11, first.first, first.second));
    assert(router.registerFromAuth(22, second.first, second.second));
    assert(router.hasGroupServer(1001));
    assert(router.hasGroupServer(1002));

    // One group has at most one group server.
    auto duplicate = authFrames(QStringLiteral("gs-a"), 1001, true);
    assert(!router.registerFromAuth(33, duplicate.first, duplicate.second));
    assert(router.stats().duplicateGroup == 1);

    // Accounts that are not group servers cannot register.
    auto ordinary = authFrames(QStringLiteral("member-a"), 1003, true);
    assert(!router.registerFromAuth(44, ordinary.first, ordinary.second));
    assert(!router.hasGroupServer(1003));

    QJsonObject publish;
    publish.insert(QStringLiteral("kind"),
                   QStringLiteral("group.exchange.publish.req"));
    publish.insert(QStringLiteral("requestId"), 42);
    publish.insert(QStringLiteral("guid"), QStringLiteral("intermediate-1001"));
    publish.insert(QStringLiteral("exchange"), QStringLiteral("g1.to.g2.alerts"));
    publish.insert(QStringLiteral("payloadType"), QStringLiteral("alarm.v1"));
    publish.insert(QStringLiteral("selector"), QStringLiteral("all_online"));
    publish.insert(QStringLiteral("sourceGroupId"), 1001);
    publish.insert(QStringLiteral("targetGroupId"), 1002);
    publish.insert(QStringLiteral("payload"), QStringLiteral("YWJj"));
    Bytes publishWire;
    assert(encodeGroupControl(publish, &publishWire));

    std::uint64_t sentTo = 0;
    Bytes delivered;
    sc::intermediate::CenterSendSink sink =
        [&sentTo, &delivered](std::uint64_t clientId, const Bytes& wire) {
            sentTo = clientId;
            delivered = wire;
            return true;
        };

    Bytes response;
    assert(router.handlePublish(11, publishWire, &response, sink));
    assert(sentTo == 22);
    assert(!response.empty());

    QJsonObject reply;
    assert(decodeGroupControl(response, &reply));
    assert(reply.value(QStringLiteral("kind")).toString() ==
           QLatin1String("group.exchange.publish.resp"));
    assert(reply.value(QStringLiteral("ok")).toBool());
    assert(!reply.value(QStringLiteral("messageId")).toString().isEmpty());

    QJsonObject deliver;
    assert(decodeGroupControl(delivered, &deliver));
    assert(deliver.value(QStringLiteral("kind")).toString() ==
           QLatin1String("group.exchange.deliver"));
    assert(deliver.value(QStringLiteral("targetGroupId")).toInt() == 1002);
    assert(deliver.value(QStringLiteral("sourceGroupId")).toInt() == 1001);
    assert(deliver.value(QStringLiteral("payload")).toString() ==
           QLatin1String("YWJj"));
    assert(router.stats().routed == 1);

    // Unknown target group is rejected without revealing group existence.
    publish.insert(QStringLiteral("targetGroupId"), 9999);
    Bytes unknownWire;
    assert(encodeGroupControl(publish, &unknownWire));
    Bytes unknownResponse;
    assert(router.handlePublish(11, unknownWire, &unknownResponse, sink));
    QJsonObject unknownReply;
    assert(decodeGroupControl(unknownResponse, &unknownReply));
    assert(!unknownReply.value(QStringLiteral("ok")).toBool());
    assert(unknownReply.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("not available")));
    assert(sentTo == 22);

    // A missing target group id is invalid.
    publish.remove(QStringLiteral("targetGroupId"));
    Bytes missingWire;
    assert(encodeGroupControl(publish, &missingWire));
    Bytes missingResponse;
    assert(router.handlePublish(11, missingWire, &missingResponse, sink));
    QJsonObject missingReply;
    assert(decodeGroupControl(missingResponse, &missingReply));
    assert(!missingReply.value(QStringLiteral("ok")).toBool());
    assert(missingReply.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("target group id is required")));

    // A group server cannot send to its own group.
    publish.insert(QStringLiteral("targetGroupId"), 1001);
    Bytes selfWire;
    assert(encodeGroupControl(publish, &selfWire));
    Bytes selfResponse;
    assert(router.handlePublish(11, selfWire, &selfResponse, sink));
    QJsonObject selfReply;
    assert(decodeGroupControl(selfResponse, &selfReply));
    assert(!selfReply.value(QStringLiteral("ok")).toBool());
    assert(selfReply.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("must differ")));

    // An unregistered connection cannot publish, and a forged source group
    // in the request is ignored (the connection's real group is used).
    publish.insert(QStringLiteral("targetGroupId"), 1002);
    publish.insert(QStringLiteral("sourceGroupId"), 1002);
    Bytes forgedWire;
    assert(encodeGroupControl(publish, &forgedWire));
    Bytes forgedResponse;
    assert(router.handlePublish(99, forgedWire, &forgedResponse, sink));
    QJsonObject forgedReply;
    assert(decodeGroupControl(forgedResponse, &forgedReply));
    assert(!forgedReply.value(QStringLiteral("ok")).toBool());
    assert(forgedReply.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("not a registered group server")));

    router.unregisterConnection(22);
    assert(!router.hasGroupServer(1002));
}

// A message forwarded by the upper server is delivered to the members of the
// target group over the existing group data path.
void testIntermediateServerDeliversForwardedMessage() {
    TempDbGuard guard{"sharepanel_intermediate_deliver"};
    const MemberGroup account = makeMemberGroup(guard.path());
    assert(authenticateMemberUpstream(account.directory, kMemberAccount,
                                       kMemberPassword, kMemberGuid,
                                       "Member A"));

    FakeCenterServer center;
    assert(center.listen(0));
    center.autoDeliver = true;
    center.deliverTargetGroupId = account.group.groupId;

    IntermediateServerOptions options;
    options.groupId = account.group.groupId;
    options.clientPort = 19206;
    options.groupServer.enabled = true;
    options.groupServer.databasePath = guard.path();
    options.uplinkEnabled = true;
    options.centerHost = "127.0.0.1";
    options.centerPort = center.port();
    options.centerAccount = "gs-center";
    options.centerPassword = "pw-center";
    options.centerGuid = "guid-gs-center";
    options.maxPayloadBytes = 262144;

    IntermediateExchangeChannelOptions channel;
    channel.exchangeId = "g1.to.g2.alerts";
    channel.allowedTypes = {"alarm.v1"};
    channel.defaultSelector = "all_online";
    channel.rateLimitPerMin = 60;
    options.exchangeChannels.push_back(channel);

    IntermediateServerHandle server;
    const auto started =
        SharePanelServerSdk::startIntermediateServer(options, &server);
    assert(started.ok());
    waitUntil([&]() { return server.stats().uplinkConnected; }, 5000);
    assert(server.stats().uplinkConnected);

    QTcpSocket member;
    const QJsonObject joined =
        joinMember(&member, options.clientPort, kMemberGuid, "Member A");
    assert(joined.value(QStringLiteral("ok")).toBool());

    QJsonObject request = publishRequest(
        9101, QStringLiteral("g1.to.g2.alerts"), QStringLiteral("alarm.v1"),
        QStringLiteral("all_online"), QByteArray("abc"), 9999);
    Bytes requestWire;
    assert(encodeGroupControl(request, &requestWire));
    member.write(TcpFrame::encode(bytesToQByteArray(requestWire)));
    member.flush();

    const QJsonObject answer =
        readControl(&member, QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!answer.isEmpty());
    assert(answer.value(QStringLiteral("ok")).toBool());
    assert(center.publishes.size() == 1);

    GroupDataRouting deliver;
    Bytes payload;
    assert(readDataFrame(&member, &deliver, &payload, 5000));
    assert(deliver.kind == kGroupDataDeliver);
    assert(deliver.targetGuid == std::string(kMemberGuid));
    assert((payload == Bytes{'a', 'b', 'c'}));
    assert(deliver.application.value(QStringLiteral("messageId")).toString() ==
           QLatin1String("ex-deliver-0001"));
    assert(deliver.application.value(QStringLiteral("sourceGroupId")).toInt() ==
           static_cast<int>(account.group.groupId));

    assert(server.close().ok());
}

// Full SDK path: the upper server registers two group servers by their
// uplink accounts and routes a member message to the target group server.
void testUpperServerRoutesToTargetGroupServer() {
    Fixture fixture = makeFixture();

    // Uplink accounts of the two group servers, each belonging to its group.
    ClientAccountInfo gsA;
    ClientAccountInfo gsB;
    std::string error;
    assert(fixture.directory->createClientAccount(
        "admin", "admin", "gs-team-a", "guid-gs-a", fixture.group.groupId,
        "pw-gs-a", "GS A", &gsA, &error, 0, false));
    assert(fixture.directory->createClientAccount(
        "admin", "admin", "gs-team-b", "guid-gs-b", fixture.otherGroup.groupId,
        "pw-gs-b", "GS B", &gsB, &error, 0, false));

    TcpServerHandle upper;
    TcpServerOptions upperOptions;
    upperOptions.port = 19300;
    upperOptions.groupServer.enabled = true;
    upperOptions.groupServer.databasePath = fixture.guard.path();
    upperOptions.groupServerAccounts = {"gs-team-a", "gs-team-b"};
    assert(SharePanelServerSdk::startTcpServer(upperOptions, &upper).ok());

    auto makeServerOptions = [&](std::uint16_t port,
                                 const std::string& account,
                                 const std::string& password,
                                 const std::string& guid,
                                 std::uint32_t groupId) {
        IntermediateServerOptions options;
        options.groupId = groupId;
        options.clientPort = port;
        options.groupServer.enabled = true;
        options.groupServer.databasePath = fixture.guard.path();
        options.uplinkEnabled = true;
        options.centerHost = "127.0.0.1";
        options.centerPort = upperOptions.port;
        options.centerAccount = account;
        options.centerPassword = password;
        options.centerGuid = guid;
        IntermediateExchangeChannelOptions channel;
        channel.exchangeId = "g1.to.g2.alerts";
        channel.allowedTypes = {"alarm.v1"};
        channel.defaultSelector = "all_online";
        options.exchangeChannels.push_back(channel);
        return options;
    };

    const auto optionsA = makeServerOptions(19301, "gs-team-a", "pw-gs-a",
                                            "guid-gs-a", fixture.group.groupId);
    const auto optionsB = makeServerOptions(19302, "gs-team-b", "pw-gs-b",
                                            "guid-gs-b", fixture.otherGroup.groupId);

    IntermediateServerHandle serverA;
    IntermediateServerHandle serverB;
    assert(SharePanelServerSdk::startIntermediateServer(optionsA, &serverA).ok());
    assert(SharePanelServerSdk::startIntermediateServer(optionsB, &serverB).ok());
    waitUntil([&]() {
        return serverA.stats().uplinkConnected && serverB.stats().uplinkConnected;
    }, 5000);
    assert(serverA.stats().uplinkConnected);
    assert(serverB.stats().uplinkConnected);

    assert(authenticateMemberUpstream(fixture.directory, kMemberAccount,
                                       kMemberPassword, kMemberGuid, "Member A"));
    assert(authenticateMemberUpstream(fixture.directory, kOutsiderAccount,
                                       kOutsiderPassword, kOutsiderGuid,
                                       "Member B"));

    QTcpSocket source;
    const QJsonObject joinedSource =
        joinMember(&source, optionsA.clientPort, kMemberGuid, "Member A");
    assert(joinedSource.value(QStringLiteral("ok")).toBool());

    QTcpSocket target;
    const QJsonObject joinedTarget =
        joinMember(&target, optionsB.clientPort, kOutsiderGuid, "Member B");
    assert(joinedTarget.value(QStringLiteral("ok")).toBool());

    QJsonObject request = publishRequest(
        9201, QStringLiteral("g1.to.g2.alerts"), QStringLiteral("alarm.v1"),
        QStringLiteral("all_online"), QByteArray("routed"),
        fixture.otherGroup.groupId);
    Bytes requestWire;
    assert(encodeGroupControl(request, &requestWire));
    source.write(TcpFrame::encode(bytesToQByteArray(requestWire)));
    source.flush();

    const QJsonObject answer =
        readControl(&source, QStringLiteral("group.exchange.publish.resp"), 5000);
    assert(!answer.isEmpty());
    assert(answer.value(QStringLiteral("ok")).toBool());

    GroupDataRouting deliver;
    Bytes payload;
    assert(readDataFrame(&target, &deliver, &payload, 5000));
    assert(deliver.kind == kGroupDataDeliver);
    assert(deliver.targetGuid == std::string(kOutsiderGuid));
    assert((payload == Bytes{'r', 'o', 'u', 't', 'e', 'd'}));

    assert(serverA.close().ok());
    assert(serverB.close().ok());
    assert(upper.close().ok());
}

// A client sends its ordinary intra group message (no group id at all). The
// source group server discovers the target is in another group, wraps the
// frame, the upper server resolves the target group from the database and
// the target group server restores the original frame for its member.
void testClientMessageCrossGroupWithoutGroupId() {
    Fixture fixture = makeFixture();

    ClientAccountInfo gsA;
    ClientAccountInfo gsB;
    std::string error;
    assert(fixture.directory->createClientAccount(
        "admin", "admin", "gs-cross-a", "guid-gs-cross-a", fixture.group.groupId,
        "pw-gs-cross-a", "GS A", &gsA, &error, 0, false));
    assert(fixture.directory->createClientAccount(
        "admin", "admin", "gs-cross-b", "guid-gs-cross-b",
        fixture.otherGroup.groupId, "pw-gs-cross-b", "GS B", &gsB, &error, 0,
        false));

    TcpServerHandle upper;
    TcpServerOptions upperOptions;
    upperOptions.port = 19310;
    upperOptions.groupServer.enabled = true;
    upperOptions.groupServer.databasePath = fixture.guard.path();
    upperOptions.groupServerAccounts = {"gs-cross-a", "gs-cross-b"};
    assert(SharePanelServerSdk::startTcpServer(upperOptions, &upper).ok());

    auto makeServerOptions = [&](std::uint16_t port,
                                 const std::string& account,
                                 const std::string& password,
                                 const std::string& guid,
                                 std::uint32_t groupId) {
        IntermediateServerOptions options;
        options.groupId = groupId;
        options.clientPort = port;
        options.groupServer.enabled = true;
        options.groupServer.databasePath = fixture.guard.path();
        options.uplinkEnabled = true;
        options.centerHost = "127.0.0.1";
        options.centerPort = upperOptions.port;
        options.centerAccount = account;
        options.centerPassword = password;
        options.centerGuid = guid;
        return options;
    };

    const auto optionsA = makeServerOptions(19311, "gs-cross-a", "pw-gs-cross-a",
                                            "guid-gs-cross-a", fixture.group.groupId);
    const auto optionsB = makeServerOptions(19312, "gs-cross-b", "pw-gs-cross-b",
                                            "guid-gs-cross-b",
                                            fixture.otherGroup.groupId);

    IntermediateServerHandle serverA;
    IntermediateServerHandle serverB;
    assert(SharePanelServerSdk::startIntermediateServer(optionsA, &serverA).ok());
    assert(SharePanelServerSdk::startIntermediateServer(optionsB, &serverB).ok());
    waitUntil([&]() {
        return serverA.stats().uplinkConnected && serverB.stats().uplinkConnected;
    }, 5000);
    assert(serverA.stats().uplinkConnected);
    assert(serverB.stats().uplinkConnected);

    assert(authenticateMemberUpstream(fixture.directory, kMemberAccount,
                                       kMemberPassword, kMemberGuid, "Member A"));
    assert(authenticateMemberUpstream(fixture.directory, kOutsiderAccount,
                                       kOutsiderPassword, kOutsiderGuid,
                                       "Member B"));

    QTcpSocket source;
    const QJsonObject joinedSource =
        joinMember(&source, optionsA.clientPort, kMemberGuid, "Member A");
    assert(joinedSource.value(QStringLiteral("ok")).toBool());

    QTcpSocket target;
    const QJsonObject joinedTarget =
        joinMember(&target, optionsB.clientPort, kOutsiderGuid, "Member B");
    assert(joinedTarget.value(QStringLiteral("ok")).toBool());

    // The client sends an ordinary group.send.req: it only knows the target
    // GUID and carries no group information whatsoever.
    QJsonObject message;
    message.insert(QStringLiteral("kind"), QStringLiteral("group.send.req"));
    message.insert(QStringLiteral("requestId"), 9301);
    message.insert(QStringLiteral("guid"), QString::fromLatin1(kMemberGuid));
    message.insert(QStringLiteral("targetGuid"),
                   QString::fromLatin1(kOutsiderGuid));
    message.insert(QStringLiteral("payload"),
                   QString::fromLatin1(QByteArray("cross-payload").toBase64()));
    Bytes wire;
    assert(encodeGroupControl(message, &wire));
    source.write(TcpFrame::encode(bytesToQByteArray(wire)));
    source.flush();

    // The source server answers ok=true immediately; the cross group hop is
    // asynchronous.
    const QJsonObject answer =
        readControl(&source, QStringLiteral("group.send.resp"), 5000);
    assert(!answer.isEmpty());
    assert(answer.value(QStringLiteral("ok")).toBool());

    // The member of the target group receives the restored group.deliver.
    const QJsonObject deliver =
        readControl(&target, QStringLiteral("group.deliver"), 5000);
    assert(!deliver.isEmpty());
    assert(deliver.value(QStringLiteral("targetGuid")).toString() ==
           QLatin1String(kOutsiderGuid));
    assert(deliver.value(QStringLiteral("senderGuid")).toString() ==
           QLatin1String(kMemberGuid));
    assert(QByteArray::fromBase64(
               deliver.value(QStringLiteral("payload")).toString().toLatin1()) ==
           QByteArray("cross-payload"));

    // A second message to the same target should hit the learned template.
    message.insert(QStringLiteral("requestId"), 9302);
    Bytes wire2;
    assert(encodeGroupControl(message, &wire2));
    source.write(TcpFrame::encode(bytesToQByteArray(wire2)));
    source.flush();
    const QJsonObject answer2 =
        readControl(&source, QStringLiteral("group.send.resp"), 5000);
    assert(!answer2.isEmpty());
    assert(answer2.value(QStringLiteral("ok")).toBool());
    const QJsonObject deliver2 =
        readControl(&target, QStringLiteral("group.deliver"), 5000);
    assert(!deliver2.isEmpty());

    // The binary group.data.req path carries no group id either and must be
    // routed the same way, restored to group.data.deliver at the target.
    GroupDataRouting dataRequest;
    dataRequest.kind = kGroupDataSendRequest;
    dataRequest.requestId = 9303;
    dataRequest.guid = kMemberGuid;
    dataRequest.targetGuid = kOutsiderGuid;
    Bytes dataWire;
    assert(buildGroupDataMessage(dataRequest, Bytes{'d', 'a', 't', 'a'},
                                 &dataWire));
    source.write(TcpFrame::encode(bytesToQByteArray(dataWire)));
    source.flush();
    GroupDataRouting dataAnswer;
    Bytes answerBody;
    assert(readDataFrame(&source, &dataAnswer, &answerBody, 5000));
    assert(dataAnswer.kind == kGroupDataSendResponse);
    assert(dataAnswer.ok);

    GroupDataRouting dataDeliver;
    Bytes dataPayload;
    assert(readDataFrame(&target, &dataDeliver, &dataPayload, 5000));
    assert(dataDeliver.kind == kGroupDataDeliver);
    assert(dataDeliver.targetGuid == std::string(kOutsiderGuid));
    assert(dataDeliver.senderGuid == std::string(kMemberGuid));
    assert((dataPayload == Bytes{'d', 'a', 't', 'a'}));

    assert(serverA.close().ok());
    assert(serverB.close().ok());
    assert(upper.close().ok());
}

// A target group that has no live group server must not look like a successful
// send: the source client receives ok=false and decides itself whether to
// resend. The same applies when a previously registered group server drops.
void testCrossGroupUnavailableTargetReportsFailure() {
    Fixture fixture = makeFixture();
    std::string error;

    ClientAccountInfo gsA;
    ClientAccountInfo gsB;
    assert(fixture.directory->createClientAccount(
        "admin", "admin", "gs-cross-a-unavailable",
        "guid-gs-cross-a-unavailable", fixture.group.groupId,
        "pw-gs-cross-a-unavailable", "GS A", &gsA, &error, 0, false));
    assert(fixture.directory->createClientAccount(
        "admin", "admin", "gs-cross-b-unavailable",
        "guid-gs-cross-b-unavailable", fixture.otherGroup.groupId,
        "pw-gs-cross-b-unavailable", "GS B", &gsB, &error, 0, false));

    TcpServerHandle upper;
    TcpServerOptions upperOptions;
    upperOptions.port = 19320;
    upperOptions.groupServer.enabled = true;
    upperOptions.groupServer.databasePath = fixture.guard.path();
    upperOptions.groupServerAccounts = {"gs-cross-a-unavailable",
                                        "gs-cross-b-unavailable"};
    assert(SharePanelServerSdk::startTcpServer(upperOptions, &upper).ok());

    auto makeServerOptions = [&](std::uint16_t port,
                                 const std::string& account,
                                 const std::string& password,
                                 const std::string& guid,
                                 std::uint32_t groupId) {
        IntermediateServerOptions options;
        options.groupId = groupId;
        options.clientPort = port;
        options.groupServer.enabled = true;
        options.groupServer.databasePath = fixture.guard.path();
        options.uplinkEnabled = true;
        options.centerHost = "127.0.0.1";
        options.centerPort = upperOptions.port;
        options.centerAccount = account;
        options.centerPassword = password;
        options.centerGuid = guid;
        return options;
    };

    const auto optionsA =
        makeServerOptions(19321, "gs-cross-a-unavailable",
                          "pw-gs-cross-a-unavailable",
                          "guid-gs-cross-a-unavailable", fixture.group.groupId);
    IntermediateServerHandle serverA;
    assert(SharePanelServerSdk::startIntermediateServer(optionsA, &serverA).ok());
    waitUntil([&]() { return serverA.stats().uplinkConnected; }, 5000);
    assert(serverA.stats().uplinkConnected);

    assert(authenticateMemberUpstream(fixture.directory, kMemberAccount,
                                       kMemberPassword, kMemberGuid, "Member A"));
    assert(authenticateMemberUpstream(fixture.directory, kOutsiderAccount,
                                       kOutsiderPassword, kOutsiderGuid,
                                       "Member B"));
    QTcpSocket source;
    const QJsonObject joined =
        joinMember(&source, optionsA.clientPort, kMemberGuid, "Member A");
    assert(joined.value(QStringLiteral("ok")).toBool());

    auto sendMessage = [&](std::uint64_t requestId) {
        QJsonObject message;
        message.insert(QStringLiteral("kind"), QStringLiteral("group.send.req"));
        message.insert(QStringLiteral("requestId"),
                       static_cast<qint64>(requestId));
        message.insert(QStringLiteral("guid"), QString::fromLatin1(kMemberGuid));
        message.insert(QStringLiteral("targetGuid"),
                       QString::fromLatin1(kOutsiderGuid));
        message.insert(QStringLiteral("payload"),
                       QString::fromLatin1(QByteArray("failure-boundary").toBase64()));
        Bytes wire;
        assert(encodeGroupControl(message, &wire));
        source.write(TcpFrame::encode(bytesToQByteArray(wire)));
        source.flush();
    };

    auto expectFailure = [&](std::uint64_t requestId) {
        const QJsonObject answer =
            readControl(&source, QStringLiteral("group.send.resp"), 5000);
        assert(!answer.isEmpty());
        assert(answer.value(QStringLiteral("requestId")).toVariant().toULongLong() ==
               requestId);
        assert(!answer.value(QStringLiteral("ok")).toBool());
        assert(answer.value(QStringLiteral("error")).toString().contains(
            QStringLiteral("target group server")));
    };

    // No target group server has registered at the upper server yet.
    sendMessage(9401);
    expectFailure(9401);

    // Once the target group server is up, the same message succeeds.
    const auto optionsB =
        makeServerOptions(19322, "gs-cross-b-unavailable",
                          "pw-gs-cross-b-unavailable",
                          "guid-gs-cross-b-unavailable",
                          fixture.otherGroup.groupId);
    IntermediateServerHandle serverB;
    assert(SharePanelServerSdk::startIntermediateServer(optionsB, &serverB).ok());
    waitUntil([&]() { return serverB.stats().uplinkConnected; }, 5000);
    assert(serverB.stats().uplinkConnected);
    sendMessage(9402);
    const QJsonObject success =
        readControl(&source, QStringLiteral("group.send.resp"), 5000);
    assert(!success.isEmpty());
    assert(success.value(QStringLiteral("ok")).toBool());

    // After the target group server drops, the upper server removes its
    // registration and the next send fails visibly instead of being dropped.
    assert(serverB.close().ok());
    waitUntil([]() { return false; }, 300);
    sendMessage(9403);
    expectFailure(9403);

    GroupDataRouting dataRequest;
    dataRequest.kind = kGroupDataSendRequest;
    dataRequest.requestId = 9404;
    dataRequest.guid = kMemberGuid;
    dataRequest.targetGuid = kOutsiderGuid;
    Bytes dataWire;
    assert(buildGroupDataMessage(dataRequest, Bytes{'d', 'a', 't', 'a'},
                                 &dataWire));
    source.write(TcpFrame::encode(bytesToQByteArray(dataWire)));
    source.flush();
    GroupDataRouting dataAnswer;
    Bytes answerBody;
    assert(readDataFrame(&source, &dataAnswer, &answerBody, 5000));
    assert(dataAnswer.kind == kGroupDataSendResponse);
    assert(dataAnswer.requestId == 9404);
    assert(!dataAnswer.ok);
    assert(dataAnswer.error.find("target group server") != std::string::npos);

    assert(serverA.close().ok());
    assert(upper.close().ok());
}

} // namespace

// A member that comes back to a group whose group server was reported as
// unusable gets the address of the instance again: without it the member
// could never tell the upper server that the instance works again. New
// members are kept away from the instance all the same.
void testUpperServerLetsReportedMemberComeBack() {
    Fixture fixture = makeFixture();

    ClientAccountInfo gsA;
    std::string error;
    assert(fixture.directory->createClientAccount(
        "admin", "admin", "gs-degraded-a", "guid-gs-degraded-a",
        fixture.group.groupId, "pw-gs-degraded-a", "GS A", &gsA, &error, 0,
        false));

    TcpServerHandle upper;
    TcpServerOptions upperOptions;
    upperOptions.port = 19330;
    upperOptions.groupServer.enabled = true;
    upperOptions.groupServer.databasePath = fixture.guard.path();
    upperOptions.groupServerAccounts = {"gs-degraded-a"};
    assert(SharePanelServerSdk::startTcpServer(upperOptions, &upper).ok());

    IntermediateServerOptions serverOptions;
    serverOptions.groupId = fixture.group.groupId;
    serverOptions.clientPort = 19331;
    serverOptions.groupServer.enabled = true;
    serverOptions.groupServer.databasePath = fixture.guard.path();
    serverOptions.uplinkEnabled = true;
    serverOptions.centerHost = "127.0.0.1";
    serverOptions.centerPort = upperOptions.port;
    serverOptions.centerAccount = "gs-degraded-a";
    serverOptions.centerPassword = "pw-gs-degraded-a";
    serverOptions.centerGuid = "guid-gs-degraded-a";

    IntermediateServerHandle server;
    assert(SharePanelServerSdk::startIntermediateServer(serverOptions, &server)
               .ok());
    waitUntil([&]() { return server.stats().uplinkConnected; }, 5000);
    assert(server.stats().uplinkConnected);

    const auto authRequest = [](const char* account, const char* password,
                                const char* guid, const char* name,
                                const QString& token = {}) {
        QJsonObject request;
        request.insert(QStringLiteral("kind"),
                       QStringLiteral("group.auth.req"));
        request.insert(QStringLiteral("requestId"), 7001);
        request.insert(QStringLiteral("account"),
                       QString::fromLatin1(account));
        request.insert(QStringLiteral("password"),
                       QString::fromLatin1(password));
        request.insert(QStringLiteral("guid"), QString::fromLatin1(guid));
        request.insert(QStringLiteral("name"), QString::fromLatin1(name));
        if (!token.isEmpty()) {
            request.insert(QStringLiteral("dispatchToken"), token);
        }
        return request;
    };

    // The member authenticates and is told where the group server is.
    QTcpSocket member;
    member.connectToHost(QHostAddress::LocalHost, upperOptions.port);
    assert(member.waitForConnected(2000));
    const QJsonObject first =
        exchange(&member,
                 authRequest(kMemberAccount, kMemberPassword, kMemberGuid,
                             "Member A"),
                 QStringLiteral("group.auth.resp"));
    assert(first.value(QStringLiteral("ok")).toBool());
    assert(first.value(QStringLiteral("groupServerPort")).toInt() ==
           serverOptions.clientPort);

    // The member reports that the instance does not answer any more.
    QJsonObject report;
    report.insert(QStringLiteral("kind"),
                  QStringLiteral("group.server.report"));
    report.insert(QStringLiteral("requestId"), 7002);
    report.insert(QStringLiteral("guid"), QString::fromLatin1(kMemberGuid));
    report.insert(QStringLiteral("reason"), QStringLiteral("unresponsive"));
    report.insert(QStringLiteral("host"), QStringLiteral("127.0.0.1"));
    report.insert(QStringLiteral("port"), serverOptions.clientPort);
    report.insert(QStringLiteral("groupId"),
                  static_cast<int>(fixture.group.groupId));
    const QJsonObject reported =
        exchange(&member, report, QStringLiteral("group.server.report.resp"));
    assert(reported.value(QStringLiteral("ok")).toBool());

    // The member comes back on the same connection: it gets the address again,
    // otherwise it could never come back at all.
    const QJsonObject again =
        exchange(&member,
                 authRequest(kMemberAccount, kMemberPassword, kMemberGuid,
                             "Member A"),
                 QStringLiteral("group.auth.resp"));
    assert(again.value(QStringLiteral("ok")).toBool());
    assert(again.value(QStringLiteral("groupServerPort")).toInt() ==
           serverOptions.clientPort);

    // A new member is kept away from the instance.
    QTcpSocket newcomer;
    newcomer.connectToHost(QHostAddress::LocalHost, upperOptions.port);
    assert(newcomer.waitForConnected(2000));
    const QJsonObject fresh =
        exchange(&newcomer,
                 authRequest(kPeerAccount, kPeerPassword, kPeerGuid,
                             "Member C"),
                 QStringLiteral("group.auth.resp"));
    assert(fresh.value(QStringLiteral("ok")).toBool());
    assert(fresh.value(QStringLiteral("groupServerPort")).toInt() == 0);
    assert(fresh.value(QStringLiteral("groupServerHost")).toString().isEmpty());
}

void testRoleSelectorsAreWhitelisted() {
    using namespace sc::intermediate;
    std::uint32_t roleId = 0;
    std::string roleName;
    assert(isKnownExchangeSelector("role_id:10"));
    assert(parseExchangeRoleIdSelector("role_id:10", &roleId));
    assert(roleId == 10);
    assert(isKnownExchangeSelector("role_name:sensor"));
    assert(parseExchangeRoleNameSelector("role_name:sensor", &roleName));
    assert(roleName == "sensor");
    assert(!isKnownExchangeSelector("role_id:0"));
    assert(!isKnownExchangeSelector("role_name:"));
}

void testBoundManagementClientCanRegisterAsGroupServer() {
    sc::intermediate::CenterExchangeRouter router;
    // No uplink account whitelist is configured: the group_servers binding is
    // what grants the promotion in the upper server.
    auto frames = groupServerAuthFrames(QStringLiteral("manager-client"), 1001,
                                        QStringLiteral("127.0.0.1"), 19111);
    assert(!router.registerFromAuth(11, frames.first, frames.second));
    assert(router.registerFromAuth(11, frames.first, frames.second, true));
    assert(router.hasGroupServer(1001));

    sc::intermediate::CenterExchangeRouter::GroupServerInfo info;
    assert(router.groupServerInfo(1001, &info));
    assert(info.host == "127.0.0.1");
    assert(info.port == 19111);
}

void runIntermediateServerTests() {
    testRoleSelectorsAreWhitelisted();
    testCenterExchangeRouterRoutesByGroupId();
    testBoundManagementClientCanRegisterAsGroupServer();
    testCenterMarksReportedGroupServerUnavailable();
    testCenterAttributesReportByGroupId();
    testCenterLetsReportedMemberComeBack();
    testUpperServerLetsReportedMemberComeBack();
    testCenterDrainsGroupServerOnPlannedShutdown();
    testIntermediateServerDeliversForwardedMessage();
    testUpperServerRoutesToTargetGroupServer();
    testClientMessageCrossGroupWithoutGroupId();
    testCrossGroupUnavailableTargetReportsFailure();
    testIntermediateServerOptionValidation();
    testIntermediateServerStartsForGroup();
    testIntermediateServerAdmitsDispatchedMember();
    testIntermediateServerRefusesUndispatchedMember();
    testIntermediateServerRefusesForeignMember();
    testIntermediateServerVerifiesDispatchToken();
    testIntermediateServerForwardsInsideGroup();
    testIntermediateServerUplinkPublishesToCenter();
    testIntermediateServerUplinkUsesManagementPromotionAuth();
    testIntermediateServerUplinkRejectsInvalidRequests();
    testIntermediateServerUplinkEnforcesRateLimit();
    testIntermediateServerWithoutUplinkIsRefused();
}

} // namespace sc::tests
