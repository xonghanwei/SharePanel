#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QStringList>
#include <QTimer>

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "SharePanel/File/MqttFileBroadcast.h"
#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

using namespace sc;
using namespace sc::sdk;

volatile sig_atomic_t g_stopRequested = 0;

void stopSignalHandler(int) {
    g_stopRequested = 1;
}

void installStopSignalHandlers() {
    std::signal(SIGINT, stopSignalHandler);
    std::signal(SIGTERM, stopSignalHandler);
}

void installStopWatcher(QCoreApplication& app) {
    auto* timer = new QTimer(&app);
    QObject::connect(timer, &QTimer::timeout, &app, [&app]() {
        if (g_stopRequested != 0) {
            app.quit();
        }
    });
    timer->start(250);
}

QString envOr(const char* name, const QString& fallback) {
    const QByteArray value = qgetenv(name);
    return value.isEmpty() ? fallback : QString::fromUtf8(value);
}

quint16 envPort(const char* name, quint16 fallback) {
    bool ok = false;
    const quint16 value = static_cast<quint16>(envOr(name, {}).toUShort(&ok));
    return ok && value != 0 ? value : fallback;
}

std::uint32_t envUInt(const char* name, std::uint32_t fallback) {
    bool ok = false;
    const auto value = envOr(name, {}).toULong(&ok);
    return ok ? static_cast<std::uint32_t>(value) : fallback;
}

std::string toStd(const QString& value) {
    return value.toStdString();
}

std::filesystem::path toPath(const QString& value) {
    return std::filesystem::path(value.toStdString());
}

QString optionValue(QCommandLineParser& parser,
                    const char* name,
                    const char* envName,
                    const QString& fallback) {
    if (parser.isSet(name)) {
        return parser.value(name);
    }
    return envOr(envName, fallback);
}

quint16 optionPort(QCommandLineParser& parser,
                   const char* name,
                   const char* envName,
                   quint16 fallback) {
    if (!parser.isSet(name)) {
        return envPort(envName, fallback);
    }
    bool ok = false;
    const auto value = parser.value(name).toUShort(&ok);
    return ok && value != 0 ? static_cast<quint16>(value) : fallback;
}

std::uint32_t optionUInt(QCommandLineParser& parser,
                         const char* name,
                         const char* envName,
                         std::uint32_t fallback) {
    if (!parser.isSet(name)) {
        return envUInt(envName, fallback);
    }
    bool ok = false;
    const auto value = parser.value(name).toULong(&ok);
    return ok ? static_cast<std::uint32_t>(value) : fallback;
}

QString dataDirectory() {
    QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (dir.isEmpty()) {
        dir = QDir::currentPath() + QStringLiteral("/sharepanel-data");
    }
    QDir().mkpath(dir);
    return dir;
}

void configureParser(QCommandLineParser* parser) {
    parser->setApplicationDescription(
        QStringLiteral("SharePanel cross-platform SDK host and standalone node"));
    parser->addHelpOption();
    parser->addVersionOption();

    parser->addOptions({
        QCommandLineOption(QStringList() << QStringLiteral("mode"),
                           QStringLiteral("server, client, broadcast-send or "
                                          "broadcast-receive"),
                           QStringLiteral("mode"), QStringLiteral("server")),
        QCommandLineOption(QStringList() << QStringLiteral("host"),
                           QStringLiteral("TCP server host"),
                           QStringLiteral("host"), QStringLiteral("127.0.0.1")),
        QCommandLineOption(QStringList() << QStringLiteral("tcp-port"),
                           QStringLiteral("TCP group port"),
                           QStringLiteral("port")),
        QCommandLineOption(QStringList() << QStringLiteral("udp-port"),
                           QStringLiteral("UDP group port; 0 disables it"),
                           QStringLiteral("port")),
        QCommandLineOption(QStringList() << QStringLiteral("ws-port"),
                           QStringLiteral("WebSocket group port; 0 disables it"),
                           QStringLiteral("port")),
        QCommandLineOption(QStringList() << QStringLiteral("db"),
                           QStringLiteral("SQLite group database path"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("super-admin"),
                           QStringLiteral("Super admin account"),
                           QStringLiteral("account")),
        QCommandLineOption(QStringList() << QStringLiteral("super-password"),
                           QStringLiteral("Super admin password"),
                           QStringLiteral("password")),
        QCommandLineOption(QStringList() << QStringLiteral("group-account"),
                           QStringLiteral("Bridge group account"),
                           QStringLiteral("account")),
        QCommandLineOption(QStringList() << QStringLiteral("group-password"),
                           QStringLiteral("Bridge group password"),
                           QStringLiteral("password")),
        QCommandLineOption(QStringList() << QStringLiteral("group-name"),
                           QStringLiteral("Bridge group display name"),
                           QStringLiteral("name")),
        QCommandLineOption(QStringList() << QStringLiteral("group-id"),
                           QStringLiteral("Known bridge group id; otherwise "
                                          "read it from group authentication"),
                           QStringLiteral("id")),
        QCommandLineOption(QStringList() << QStringLiteral("guid"),
                           QStringLiteral("Local client GUID"),
                           QStringLiteral("guid")),
        QCommandLineOption(QStringList() << QStringLiteral("name"),
                           QStringLiteral("Local client display name"),
                           QStringLiteral("name")),
        QCommandLineOption(QStringList() << QStringLiteral("broker"),
                           QStringLiteral("MQTT broker URI; empty disables MQTT"),
                           QStringLiteral("uri")),
        QCommandLineOption(QStringList() << QStringLiteral("mqtt-topic"),
                           QStringLiteral("Base MQTT topic"),
                           QStringLiteral("topic")),
        QCommandLineOption(QStringList() << QStringLiteral("mqtt-subscribe-topic"),
                           QStringLiteral("MQTT subscribe topic; keep the base "
                                          "topic when group auth is enabled"),
                           QStringLiteral("topic")),
        QCommandLineOption(QStringList() << QStringLiteral("file"),
                           QStringLiteral("Local file to broadcast"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("remote-path"),
                           QStringLiteral("Receiver-relative broadcast path"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("incoming-dir"),
                           QStringLiteral("Directory for received files"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("outgoing-dir"),
                           QStringLiteral("Directory for pull source files"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("chunk-size"),
                           QStringLiteral("Broadcast chunk size in bytes"),
                           QStringLiteral("bytes")),
    });
}

GroupClientProfile makeGroupClient(const QString& account,
                                   const QString& password,
                                   const QString& guid,
                                   const QString& name) {
    GroupClientProfile profile;
    profile.account = toStd(account);
    profile.password = toStd(password);
    profile.guid = toStd(guid);
    profile.name = toStd(name);
    profile.authHandler =
        [guid](bool ok, std::uint32_t groupId, const std::string& error) {
            qInfo().noquote() << "group auth guid=" << guid << "ok=" << ok
                              << "groupId=" << groupId
                              << "error=" << QString::fromStdString(error);
        };
    profile.peerListHandler =
        [](const std::vector<GroupPeerInfo>& peers, const std::string&) {
            qInfo().noquote() << "group peers=" << peers.size();
        };
    return profile;
}

bool ensureBridgeGroup(GroupAdminHandle* admin,
                       const QString& account,
                       const QString& password,
                       const QString& name,
                       const QString& superAdmin,
                       const QString& superPassword,
                       GroupInfo* out,
                       QString* error) {
    std::vector<GroupInfo> groups;
    auto result = admin->listGroups(&groups);
    if (!result.ok()) {
        *error = QString::fromStdString(result.message);
        return false;
    }
    for (const GroupInfo& group : groups) {
        if (QString::fromStdString(group.account) == account) {
            *out = group;
            return true;
        }
    }

    GroupInfo created;
    result = admin->createGroup(toStd(superAdmin), toStd(superPassword),
                                toStd(account), toStd(password), toStd(name),
                                0, &created);
    if (!result.ok()) {
        *error = QString::fromStdString(result.message);
        return false;
    }
    *out = created;
    return true;
}

MqttOptions makeMqttOptions(const QString& broker,
                            const QString& topic,
                            const QString& subscribeTopic,
                            const GroupClientProfile& profile,
                            const GroupServerOptions& groupServer = {}) {
    MqttOptions options;
    options.brokerUri = toStd(broker);
    options.topic = toStd(topic);
    options.subscribeTopic =
        subscribeTopic.isEmpty() ? toStd(topic) : toStd(subscribeTopic);
    options.groupClient = profile;
    options.groupServer = groupServer;
    return options;
}

int runServer(QCoreApplication& app, QCommandLineParser& parser) {
    const QString defaultDir = dataDirectory();
    const QString dbPath = optionValue(parser, "db", "SHAREPANEL_DB",
                                       defaultDir + QStringLiteral("/sharepanel_groups.sqlite3"));
    const QString superAdmin = optionValue(parser, "super-admin",
                                           "SHAREPANEL_SUPER_ADMIN",
                                           QStringLiteral("admin"));
    const QString superPassword = optionValue(parser, "super-password",
                                              "SHAREPANEL_SUPER_PASSWORD",
                                              QStringLiteral("admin"));
    const QString groupAccount = optionValue(parser, "group-account",
                                             "SHAREPANEL_GROUP",
                                             QStringLiteral("admin1"));
    const QString groupPassword = optionValue(parser, "group-password",
                                              "SHAREPANEL_GROUP_PASSWORD",
                                              QStringLiteral("secret"));
    const QString groupName = optionValue(parser, "group-name",
                                          "SHAREPANEL_GROUP_NAME",
                                          QStringLiteral("SharePanel Bridge"));
    const quint16 tcpPort = optionPort(parser, "tcp-port",
                                       "SHAREPANEL_TCP_PORT", 19020);
    const quint16 udpPort = optionPort(parser, "udp-port",
                                       "SHAREPANEL_UDP_PORT", 0);
    const quint16 wsPort = optionPort(parser, "ws-port",
                                      "SHAREPANEL_WS_PORT", 0);
    const QString broker = optionValue(parser, "broker",
                                       "SHAREPANEL_MQTT_BROKER", {});
    const QString mqttTopic = optionValue(parser, "mqtt-topic",
                                          "SHAREPANEL_MQTT_TOPIC",
                                          QStringLiteral("sharepanel/mqtt"));
    const QString mqttSubscribe = optionValue(parser, "mqtt-subscribe-topic",
                                              "SHAREPANEL_MQTT_SUBSCRIBE_TOPIC",
                                              mqttTopic);

    GroupServerOptions groupOptions;
    groupOptions.enabled = true;
    groupOptions.databasePath = toStd(dbPath);

    GroupAdminHandle admin;
    auto result = SharePanelSdk::openGroupDatabase(groupOptions, &admin);
    if (!result.ok()) {
        qCritical().noquote() << "open group database failed:"
                              << QString::fromStdString(result.message);
        return 2;
    }
    GroupInfo group;
    QString groupError;
    if (!ensureBridgeGroup(&admin, groupAccount, groupPassword, groupName,
                           superAdmin, superPassword, &group, &groupError)) {
        qCritical().noquote() << "ensure bridge group failed:" << groupError;
        return 3;
    }
    qInfo().noquote() << "bridge group account=" << groupAccount
                      << "id=" << group.groupId;

    TcpServerHandle tcp;
    TcpServerOptions tcpOptions;
    tcpOptions.port = tcpPort;
    tcpOptions.groupServer = groupOptions;
    result = SharePanelSdk::startTcpServer(tcpOptions, &tcp);
    if (!result.ok()) {
        qCritical().noquote() << "start TCP server failed:"
                              << QString::fromStdString(result.message);
        return 4;
    }
    qInfo().noquote() << "tcp server listening on port" << tcpPort;

    ServerHandle udp;
    if (udpPort != 0) {
        UdpServerOptions udpOptions;
        udpOptions.port = udpPort;
        udpOptions.groupServer = groupOptions;
        result = SharePanelSdk::startUdpServer(udpOptions, &udp);
        if (!result.ok()) {
            qCritical().noquote() << "start UDP server failed:"
                                  << QString::fromStdString(result.message);
            return 5;
        }
        qInfo().noquote() << "udp server listening on port" << udpPort;
    }

    WebSocketHandle ws;
    if (wsPort != 0) {
        WebSocketServerOptions wsOptions;
        wsOptions.url = QStringLiteral("ws://0.0.0.0:%1").arg(wsPort).toStdString();
        wsOptions.topic = toStd(mqttTopic);
        wsOptions.groupServer = groupOptions;
        result = SharePanelSdk::startWebSocketServer(wsOptions, &ws);
        if (!result.ok()) {
            qCritical().noquote() << "start WebSocket server failed:"
                                  << QString::fromStdString(result.message);
            return 6;
        }
        qInfo().noquote() << "websocket server listening on port" << wsPort;
    }

    MqttHandle mqtt;
    if (!broker.isEmpty()) {
        MqttServerOptions mqttOptions =
            makeMqttOptions(broker, mqttTopic, mqttSubscribe, {}, groupOptions);
        result = SharePanelSdk::startMqttServer(mqttOptions, &mqtt);
        if (!result.ok()) {
            qCritical().noquote() << "start MQTT bridge failed:"
                                  << QString::fromStdString(result.message);
            return 7;
        }
        qInfo().noquote() << "mqtt bridge connected topic=" << mqttTopic;
    }

    installStopWatcher(app);
    return app.exec();
}

int runClient(QCoreApplication& app, QCommandLineParser& parser) {
    const QString host = optionValue(parser, "host", "SHAREPANEL_HOST",
                                     QStringLiteral("127.0.0.1"));
    const quint16 tcpPort = optionPort(parser, "tcp-port",
                                       "SHAREPANEL_TCP_PORT", 19020);
    const QString defaultDir = dataDirectory();
    const QString account = optionValue(parser, "group-account",
                                        "SHAREPANEL_GROUP",
                                        QStringLiteral("admin1"));
    const QString password = optionValue(parser, "group-password",
                                         "SHAREPANEL_GROUP_PASSWORD",
                                         QStringLiteral("secret"));
    const QString guid = optionValue(parser, "guid", "SHAREPANEL_GUID",
                                     QStringLiteral("guid-node-client"));
    const QString name = optionValue(parser, "name", "SHAREPANEL_NAME",
                                     QStringLiteral("SharePanel Node"));
    const QString incoming = optionValue(parser, "incoming-dir",
                                         "SHAREPANEL_INCOMING",
                                         defaultDir + QStringLiteral("/incoming"));

    TcpClientOptions options;
    options.host = toStd(host);
    options.port = tcpPort;
    options.groupClient = makeGroupClient(account, password, guid, name);
    options.groupClient.dataMessageHandler =
        [](const std::string& senderGuid, const Bytes& payload) {
            qInfo().noquote() << "group data from"
                              << QString::fromStdString(senderGuid)
                              << "bytes=" << payload.size();
        };
    QDir().mkpath(incoming);

    TcpClientHandle client;
    auto result = SharePanelSdk::connectTcpClient(options, &client);
    if (!result.ok()) {
        qCritical().noquote() << "connect TCP failed:"
                              << QString::fromStdString(result.message);
        return 2;
    }
    qInfo().noquote() << "tcp client connected host=" << host
                      << "port=" << tcpPort;

    auto* authTimer = new QTimer(&app);
    QObject::connect(authTimer, &QTimer::timeout, &app, [&]() {
        if (!client.groupAuthState().authenticated) {
            return;
        }
        authTimer->stop();
        const auto listed = client.requestGroupClients();
        qInfo().noquote() << "group client list requested result="
                          << QString::fromStdString(statusName(listed.status))
                          << "groupId=" << client.groupAuthState().groupId;
    });
    authTimer->start(20);

    installStopWatcher(app);
    return app.exec();
}

int runBroadcastSend(QCoreApplication& app, QCommandLineParser& parser) {
    const QString defaultDir = dataDirectory();
    const QString broker = optionValue(parser, "broker",
                                       "SHAREPANEL_MQTT_BROKER", {});
    if (broker.isEmpty()) {
        qCritical() << "broadcast-send requires --broker";
        return 2;
    }
    const QString topic = optionValue(parser, "mqtt-topic",
                                      "SHAREPANEL_MQTT_TOPIC",
                                      QStringLiteral("sharepanel/mqtt"));
    const QString subscribeTopic = optionValue(parser, "mqtt-subscribe-topic",
                                               "SHAREPANEL_MQTT_SUBSCRIBE_TOPIC",
                                               topic);
    const QString account = optionValue(parser, "group-account",
                                        "SHAREPANEL_GROUP",
                                        QStringLiteral("admin1"));
    const QString password = optionValue(parser, "group-password",
                                         "SHAREPANEL_GROUP_PASSWORD",
                                         QStringLiteral("secret"));
    const QString guid = optionValue(parser, "guid", "SHAREPANEL_GUID",
                                     QStringLiteral("guid-node-sender"));
    const QString name = optionValue(parser, "name", "SHAREPANEL_NAME",
                                     QStringLiteral("SharePanel Sender"));
    const std::uint32_t fixedGroupId = optionUInt(parser, "group-id",
                                                  "SHAREPANEL_GROUP_ID", 0);
    const QString file = optionValue(parser, "file", "SHAREPANEL_FILE", {});
    const QString remotePath = optionValue(parser, "remote-path",
                                           "SHAREPANEL_REMOTE_PATH", {});
    if (file.isEmpty()) {
        qCritical() << "broadcast-send requires --file";
        return 2;
    }
    if (fixedGroupId == 0 && account.isEmpty()) {
        qCritical() << "broadcast-send requires --group-id or group credentials";
        return 2;
    }

    const auto profile = makeGroupClient(account, password, guid, name);
    auto mqttOptions = makeMqttOptions(broker, topic, subscribeTopic, profile);
    MqttHandle mqtt;
    auto result = SharePanelSdk::connectMqttClient(mqttOptions, &mqtt);
    if (!result.ok()) {
        qCritical().noquote() << "connect MQTT failed:"
                              << QString::fromStdString(result.message);
        return 3;
    }

    filetransfer::MqttFileBroadcastOptions broadcastOptions;
    broadcastOptions.selfGuid = toStd(guid);
    broadcastOptions.groupId = fixedGroupId;
    broadcastOptions.topicPrefix = toStd(topic);
    broadcastOptions.chunkSize = optionUInt(parser, "chunk-size",
                                            "SHAREPANEL_CHUNK_SIZE",
                                            static_cast<std::uint32_t>(
                                                filetransfer::kDefaultChunkBytes));
    filetransfer::MqttFileBroadcast broadcaster(
        broadcastOptions,
        [&mqtt](const std::string& targetTopic, const Bytes& frame) {
            return mqtt.publishToTopic(targetTopic, frame);
        });

    int exitCode = 4;
    auto* publishTimer = new QTimer(&app);
    QObject::connect(publishTimer, &QTimer::timeout, &app, [&]() {
        std::uint32_t groupId = fixedGroupId;
        if (groupId == 0) {
            const auto state = mqtt.groupAuthState();
            if (!state.authenticated) {
                return;
            }
            groupId = state.groupId;
            broadcaster.setGroupId(groupId);
        }
        publishTimer->stop();
        std::string distributionId;
        const auto published = broadcaster.broadcastFile(
            toPath(file), toStd(remotePath), &distributionId);
        if (published.ok()) {
            qInfo().noquote() << "broadcast sent id="
                              << QString::fromStdString(distributionId)
                              << "groupId=" << groupId;
            exitCode = 0;
        } else {
            qCritical().noquote() << "broadcast failed:"
                                  << QString::fromStdString(published.message);
        }
        QTimer::singleShot(100, &app, &QCoreApplication::quit);
    });
    publishTimer->start(20);
    app.exec();
    return exitCode;
}

int runBroadcastReceive(QCoreApplication& app, QCommandLineParser& parser) {
    const QString broker = optionValue(parser, "broker",
                                       "SHAREPANEL_MQTT_BROKER", {});
    if (broker.isEmpty()) {
        qCritical() << "broadcast-receive requires --broker";
        return 2;
    }
    const QString topic = optionValue(parser, "mqtt-topic",
                                      "SHAREPANEL_MQTT_TOPIC",
                                      QStringLiteral("sharepanel/mqtt"));
    const QString subscribeTopic = optionValue(parser, "mqtt-subscribe-topic",
                                               "SHAREPANEL_MQTT_SUBSCRIBE_TOPIC",
                                               topic);
    const QString account = optionValue(parser, "group-account",
                                        "SHAREPANEL_GROUP",
                                        QStringLiteral("admin1"));
    const QString password = optionValue(parser, "group-password",
                                         "SHAREPANEL_GROUP_PASSWORD",
                                         QStringLiteral("secret"));
    const QString guid = optionValue(parser, "guid", "SHAREPANEL_GUID",
                                     QStringLiteral("guid-node-receiver"));
    const QString name = optionValue(parser, "name", "SHAREPANEL_NAME",
                                     QStringLiteral("SharePanel Receiver"));
    const std::uint32_t groupId = optionUInt(parser, "group-id",
                                             "SHAREPANEL_GROUP_ID", 0);
    if (groupId == 0 && account.isEmpty()) {
        qCritical() << "broadcast-receive requires --group-id or group credentials";
        return 2;
    }
    const QString incoming = optionValue(
        parser, "incoming-dir", "SHAREPANEL_INCOMING",
        dataDirectory() + QStringLiteral("/mqtt-incoming"));
    QDir().mkpath(incoming);

    const auto profile = makeGroupClient(account, password, guid, name);
    auto mqttOptions = makeMqttOptions(broker, topic, subscribeTopic, profile);
    MqttHandle mqtt;
    auto result = SharePanelSdk::connectMqttClient(mqttOptions, &mqtt);
    if (!result.ok()) {
        qCritical().noquote() << "connect MQTT failed:"
                              << QString::fromStdString(result.message);
        return 3;
    }

    filetransfer::MqttFileBroadcastOptions broadcastOptions;
    broadcastOptions.selfGuid = toStd(guid);
    broadcastOptions.groupId = groupId;
    broadcastOptions.topicPrefix = toStd(topic);
    broadcastOptions.incomingDirectory = toPath(incoming);
    broadcastOptions.groupState = [&mqtt]() { return mqtt.groupAuthState(); };
    filetransfer::MqttFileBroadcast receiver(
        broadcastOptions,
        [&mqtt](const std::string& targetTopic, const Bytes& frame) {
            return mqtt.publishToTopic(targetTopic, frame);
        });
    receiver.setEventHandler([](const filetransfer::FileTransferEvent& event) {
        qInfo().noquote() << "broadcast event type="
                          << static_cast<int>(event.type)
                          << "id=" << QString::fromStdString(event.transferId)
                          << "bytes=" << event.transferredBytes << "/"
                          << event.totalSize
                          << "error=" << QString::fromStdString(event.message);
    });
    mqtt.setTopicDataHandler(
        [&receiver](const std::string& targetTopic, const Bytes& frame) {
            std::string error;
            if (!receiver.handleFrame(targetTopic, frame, &error)) {
                return false;
            }
            if (!error.empty()) {
                qWarning().noquote() << "drop broadcast frame:"
                                     << QString::fromStdString(error);
            }
            return true;
        });

    qInfo().noquote() << "mqtt broadcast receiver ready topic=" << topic
                      << "incoming=" << incoming;
    installStopWatcher(app);
    return app.exec();
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("SharePanel"));
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-node"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));
    installStopSignalHandlers();

    QCommandLineParser parser;
    configureParser(&parser);
    parser.process(app);

    const QString mode = optionValue(parser, "mode", "SHAREPANEL_MODE",
                                     QStringLiteral("server"));
    if (mode == QStringLiteral("server")) {
        return runServer(app, parser);
    }
    if (mode == QStringLiteral("client")) {
        return runClient(app, parser);
    }
    if (mode == QStringLiteral("broadcast-send")) {
        return runBroadcastSend(app, parser);
    }
    if (mode == QStringLiteral("broadcast-receive")) {
        return runBroadcastReceive(app, parser);
    }

    qCritical().noquote() << "unknown mode:" << mode;
    return 1;
}
