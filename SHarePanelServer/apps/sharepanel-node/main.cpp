#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QStandardPaths>
#include <QStringList>
#include <QTimer>

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "SharePanel/SDK/SharePanelServerSdk.h"
#include "SharePanel/Supervisor/SupervisorControl.h"
#include "accessconsolemonitor.h"
#include "adminwebserver.h"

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

QString dataDirectory();

QString envOr(const char* name, const QString& fallback) {
    const QByteArray value = qgetenv(name);
    return value.isEmpty() ? fallback : QString::fromUtf8(value);
}

quint16 envPort(const char* name, quint16 fallback) {
    bool ok = false;
    const quint16 value = static_cast<quint16>(envOr(name, {}).toUShort(&ok));
    return ok && value != 0 ? value : fallback;
}

quint16 envPortAllowZero(const char* name, quint16 fallback) {
    const QString raw = envOr(name, {});
    if (raw.isEmpty()) {
        return fallback;
    }
    bool ok = false;
    const auto value = raw.toUShort(&ok);
    return ok ? static_cast<quint16>(value) : fallback;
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

QString envFirst(std::initializer_list<const char*> names, const QString& fallback) {
    for (const char* name : names) {
        const QByteArray value = qgetenv(name);
        if (!value.isEmpty()) {
            return QString::fromUtf8(value);
        }
    }
    return fallback;
}

void applyGroupDatabaseOptions(QCommandLineParser& parser,
                               const QString& dbPath,
                               GroupServerOptions* options) {
    if (!options) {
        return;
    }
    options->enabled = true;
    options->databasePath = toStd(dbPath);
    const QString driver = optionValue(parser, "db-driver", "SHAREPANEL_DB_DRIVER",
                                       QStringLiteral("sqlite"));
    options->databaseDriver = toStd(driver.trimmed().toLower());
    PostgresStoreOptions& pg = options->postgres;
    pg.host = toStd(optionValue(parser, "pg-host", "SHAREPANEL_PG_HOST",
                                QString::fromStdString(pg.host)));
    const QString portText = optionValue(parser, "pg-port", "SHAREPANEL_PG_PORT",
                                         QString::number(pg.port));
    bool portOk = false;
    const uint portValue = portText.toUInt(&portOk);
    if (portOk && portValue > 0 && portValue <= 65535) {
        pg.port = static_cast<std::uint16_t>(portValue);
    }
    pg.databaseName = toStd(optionValue(parser, "pg-db", "SHAREPANEL_PG_DATABASE",
                                        QString::fromStdString(pg.databaseName)));
    pg.user = toStd(optionValue(parser, "pg-user", "SHAREPANEL_PG_USER",
                                QString::fromStdString(pg.user.empty() ? "postgres" : pg.user)));
    pg.password = toStd(envFirst({"SHAREPANEL_DB_PASSWORD",
                                  "SHAREPANEL_PG_PASSWORD",
                                  "PGPASSWORD"},
                                 QString::fromStdString(pg.password)));
    pg.sslMode = toStd(optionValue(parser, "pg-sslmode", "SHAREPANEL_PG_SSLMODE",
                                   QString::fromStdString(pg.sslMode)));
    pg.poolSize = optionUInt(parser, "pg-pool-size", "SHAREPANEL_PG_POOL_SIZE",
                             pg.poolSize);
    pg.connectTimeoutMs = optionUInt(parser, "pg-connect-timeout-ms",
                                     "SHAREPANEL_PG_CONNECT_TIMEOUT_MS",
                                     pg.connectTimeoutMs);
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
        QStringLiteral("SharePanel server node (group database and transport listeners)"));
    parser->addHelpOption();
    parser->addVersionOption();

    parser->addOptions({
        QCommandLineOption(QStringList() << QStringLiteral("mode"),
                           QStringLiteral("server"),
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
        QCommandLineOption(QStringList() << QStringLiteral("group-server-account"),
                           QStringLiteral("Account of a group server uplink; "
                                          "repeat for more than one group"),
                           QStringLiteral("account")),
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
        QCommandLineOption(QStringList() << QStringLiteral("db-driver"),
                           QStringLiteral("Group database driver: sqlite or postgres"),
                           QStringLiteral("driver"), QStringLiteral("sqlite")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-host"),
                           QStringLiteral("PostgreSQL host"),
                           QStringLiteral("host")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-port"),
                           QStringLiteral("PostgreSQL port"),
                           QStringLiteral("port"), QStringLiteral("5432")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-db"),
                           QStringLiteral("PostgreSQL database name"),
                           QStringLiteral("name")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-user"),
                           QStringLiteral("PostgreSQL user"),
                           QStringLiteral("user")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-sslmode"),
                           QStringLiteral("PostgreSQL sslmode (disable, allow, prefer, require, verify-ca, verify-full)"),
                           QStringLiteral("mode")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-pool-size"),
                           QStringLiteral("PostgreSQL connection pool size"),
                           QStringLiteral("count")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-connect-timeout-ms"),
                           QStringLiteral("PostgreSQL connection timeout in milliseconds"),
                           QStringLiteral("ms")),
        QCommandLineOption(QStringList() << QStringLiteral("web-port"),
                           QStringLiteral("Embedded super admin web port; 0 disables it"),
                           QStringLiteral("port"), QStringLiteral("0")),
        QCommandLineOption(QStringList() << QStringLiteral("web-host"),
                           QStringLiteral("Embedded super admin web bind address"),
                           QStringLiteral("host"), QStringLiteral("0.0.0.0")),
        QCommandLineOption(QStringList() << QStringLiteral("html"),
                           QStringLiteral("Embedded admin console HTML path"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("supervisor-bin"),
                           QStringLiteral("Supervisor executable path"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("supervisor-config"),
                           QStringLiteral("Supervisor config path"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("log-dir"),
                           QStringLiteral("Supervisor log directory"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("links"),
                           QStringLiteral("Server links JSON override path"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("link-host"),
                           QStringLiteral("Host used in generated server links"),
                           QStringLiteral("host")),
    });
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

// Group clients log in with individual client accounts; the group is resolved
// from the client guid, never from the login account. Derive a stable ASCII
// account from the guid by default (accounts must not contain Chinese chars).

// Find the bridge group by its (unchanged) group account and make sure a
// client account exists for this guid before the connection authenticates.
// A zero groupId means "resolve it from groupAccount" via listGroups.

// Open the same group database the bridge server uses, provision the client
// account and return the credentials the connection should log in with.

MqttOptions makeMqttOptions(const QString& broker,
                            const QString& topic,
                            const QString& subscribeTopic,
                            const GroupServerOptions& groupServer) {
    MqttOptions options;
    options.brokerUri = toStd(broker);
    options.topic = toStd(topic);
    options.subscribeTopic =
        subscribeTopic.isEmpty() ? toStd(topic) : toStd(subscribeTopic);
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
    applyGroupDatabaseOptions(parser, dbPath, &groupOptions);

    GroupAdminHandle admin;
    auto result = SharePanelServerSdk::openGroupDatabase(groupOptions, &admin);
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
    for (const QString& account : parser.values(QStringLiteral("group-server-account"))) {
        tcpOptions.groupServerAccounts.push_back(account.toStdString());
    }
    // The state of the group servers is the state of the groups: an operator
    // has to see when an instance is reported as unusable and when it works
    // again.
    tcpOptions.groupServerEventHandler = [](const std::string& event) {
        qInfo().noquote() << QString::fromStdString(event);
    };
    result = SharePanelServerSdk::startTcpServer(tcpOptions, &tcp);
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
        result = SharePanelServerSdk::startUdpServer(udpOptions, &udp);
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
        result = SharePanelServerSdk::startWebSocketServer(wsOptions, &ws);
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
            makeMqttOptions(broker, mqttTopic, mqttSubscribe, groupOptions);
        result = SharePanelServerSdk::startMqttServer(mqttOptions, &mqtt);
        if (!result.ok()) {
            qCritical().noquote() << "start MQTT bridge failed:"
                                  << QString::fromStdString(result.message);
            return 7;
        }
        qInfo().noquote() << "mqtt bridge connected topic=" << mqttTopic;
    }

    // 每个服务器自带同进程 Web 控制台：接入服务器的聚合监控页与本进程共用
    // GroupAdminHandle，不再由单独的 sharepanel-admin-web 进程承载。
    spadmin::AdminWebServer* embeddedWeb = nullptr;
    AccessConsoleMonitor* consoleMonitor = nullptr;
    const quint16 webPort = optionPort(parser, "web-port",
                                       "SHAREPANEL_ADMIN_HTTP_PORT", 0);
    if (webPort != 0) {
        const QString webHost = optionValue(parser, "web-host",
                                            "SHAREPANEL_ADMIN_HOST",
                                            QStringLiteral("0.0.0.0"));
        const QString htmlPath = optionValue(
            parser, "html", "SHAREPANEL_ADMIN_HTML",
            QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("admin_console.html")));
        const QString supervisorBin = optionValue(parser, "supervisor-bin",
                                                  "SHAREPANEL_SUPERVISOR_BIN",
                                                  QDir(QCoreApplication::applicationDirPath())
                                                      .filePath(QStringLiteral("sharepanel-supervisor")));
        const QString supervisorConfig = optionValue(parser, "supervisor-config",
                                                     "SHAREPANEL_SUPERVISOR_CONFIG", QString());
        const QString logDir = optionValue(parser, "log-dir",
                                           "SHAREPANEL_SUPERVISOR_LOG_DIR",
                                           QDir(QDir::homePath()).filePath(QStringLiteral("logs/supervisor")));

        spadmin::AdminWebServer::Options webOptions;
        webOptions.htmlPath = htmlPath;
        webOptions.supervisorBin = supervisorBin;
        webOptions.supervisorConfig = supervisorConfig;
        webOptions.logDir = logDir;
        webOptions.databaseDriver = QString::fromStdString(groupOptions.databaseDriver);
        webOptions.databasePath =
            (webOptions.databaseDriver == QLatin1String("postgres") ||
             webOptions.databaseDriver == QLatin1String("postgresql") ||
             webOptions.databaseDriver == QLatin1String("pgsql") ||
             webOptions.databaseDriver == QLatin1String("psql") ||
             webOptions.databaseDriver == QLatin1String("qpsql"))
                ? QStringLiteral("%1:%2/%3")
                      .arg(QString::fromStdString(groupOptions.postgres.host))
                      .arg(groupOptions.postgres.port)
                      .arg(QString::fromStdString(groupOptions.postgres.databaseName))
                : dbPath;
        webOptions.webPort = webPort;

        AccessConsoleMonitor::Options monitorOptions;
        monitorOptions.logDir = logDir;
        monitorOptions.linksPath = optionValue(parser, "links",
                                               "SHAREPANEL_ACCESS_LINKS", QString());
        monitorOptions.supervisorBin = supervisorBin;
        monitorOptions.supervisorConfig = supervisorConfig;
        monitorOptions.linkHost = optionValue(parser, "link-host",
                                              "SHAREPANEL_ACCESS_LINK_HOST", QString());
        consoleMonitor = new AccessConsoleMonitor(admin, monitorOptions, &app);
        consoleMonitor->start();
        webOptions.monitor = consoleMonitor;

        embeddedWeb = new spadmin::AdminWebServer(admin, webOptions, &app);
        if (!embeddedWeb->listen(QHostAddress(webHost), webPort)) {
            qCritical().noquote() << "start embedded admin web failed on port" << webPort;
            return 8;
        }
        qInfo().noquote() << "embedded admin web console listening on" << webHost << webPort;
    }

    installStopWatcher(app);
    sc::supervisor::SupervisorControl::attach(app);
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

    qCritical().noquote() << "unsupported mode:" << mode
                      << "(this node only serves the server role)";
    return 1;
}
