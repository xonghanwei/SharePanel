#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QStringList>
#include <QTimer>

#include "SharePanel/Runtime/SoftwareWatchdog.h"
#include "SharePanel/Supervisor/SupervisorControl.h"
#include "config/GroupServerConfig.h"
#include "control/GroupManagementLog.h"
#include "control/GroupManagementWeb.h"
#include "control/GroupServerRegistry.h"

#include <csignal>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

namespace {

using namespace spgs;

volatile sig_atomic_t g_stopRequested = 0;

constexpr int kPlannedShutdownExitCode = 75;

void stopSignalHandler(int) {
    g_stopRequested = 1;
}

void installStopSignalHandlers() {
    std::signal(SIGINT, stopSignalHandler);
    std::signal(SIGTERM, stopSignalHandler);
}

QString envOr(const char* name, const QString& fallback) {
    const QByteArray value = qgetenv(name);
    return value.isEmpty() ? fallback : QString::fromUtf8(value);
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

bool optionPortStrict(QCommandLineParser& parser,
                      const char* name,
                      const char* envName,
                      quint16 fallback,
                      bool allowZero,
                      quint16* out,
                      QString* error) {
    QString raw;
    bool given = false;
    if (parser.isSet(name)) {
        raw = parser.value(name);
        given = true;
    } else {
        const QByteArray env = qgetenv(envName);
        if (!env.isEmpty()) {
            raw = QString::fromUtf8(env);
            given = true;
        }
    }
    if (!given || raw.isEmpty()) {
        *out = fallback;
        return true;
    }
    bool ok = false;
    const auto value = raw.toUShort(&ok);
    if (!ok) {
        *error = QStringLiteral("--%1 is not a valid port: %2")
                     .arg(QString::fromLatin1(name), raw);
        return false;
    }
    if (value == 0 && !allowZero) {
        *error = QStringLiteral("--%1 must not be zero")
                     .arg(QString::fromLatin1(name));
        return false;
    }
    *out = static_cast<quint16>(value);
    return true;
}

bool optionUIntStrict(QCommandLineParser& parser,
                      const char* name,
                      const char* envName,
                      std::uint32_t fallback,
                      std::uint32_t* out,
                      QString* error) {
    QString raw;
    bool given = false;
    if (parser.isSet(name)) {
        raw = parser.value(name);
        given = true;
    } else {
        const QByteArray env = qgetenv(envName);
        if (!env.isEmpty()) {
            raw = QString::fromUtf8(env);
            given = true;
        }
    }
    if (!given || raw.isEmpty()) {
        *out = fallback;
        return true;
    }
    bool ok = false;
    const auto value = raw.toULong(&ok);
    if (!ok) {
        *error = QStringLiteral("--%1 is not a valid number: %2")
                     .arg(QString::fromLatin1(name), raw);
        return false;
    }
    *out = static_cast<std::uint32_t>(value);
    return true;
}

std::uint32_t optionUInt(QCommandLineParser& parser,
                         const char* name,
                         const char* envName,
                         std::uint32_t fallback) {
    bool ok = false;
    const QString raw = optionValue(parser, name, envName, {});
    if (raw.isEmpty()) return fallback;
    const auto value = raw.toULong(&ok);
    return ok ? static_cast<std::uint32_t>(value) : fallback;
}

std::size_t optionSize(QCommandLineParser& parser,
                       const char* name,
                       const char* envName,
                       std::size_t fallback) {
    bool ok = false;
    const QString raw = optionValue(parser, name, envName, {});
    if (raw.isEmpty()) return fallback;
    const auto value = raw.toULongLong(&ok);
    return ok ? static_cast<std::size_t>(value) : fallback;
}

std::string toStd(const QString& value) {
    return value.toStdString();
}

QString dataDirectory() {
    const QString base =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (!base.isEmpty()) {
        QDir().mkpath(base);
        return base;
    }
    return QDir::currentPath();
}

void configureParser(QCommandLineParser* parser) {
    parser->setApplicationDescription(
        QStringLiteral("SharePanel group server (one instance, threaded groups, "
                       "Web console and optional desktop UI)"));
    parser->addHelpOption();
    parser->addVersionOption();
    sc::addSoftwareWatchdogOptions(*parser);

    parser->addOptions({
        QCommandLineOption(QStringList() << QStringLiteral("config"),
                           QStringLiteral("JSON configuration file (groups[], web, ui)"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("ui"),
                           QStringLiteral("Start the desktop management UI alongside Web")),
        QCommandLineOption(QStringList() << QStringLiteral("web-port"),
                           QStringLiteral("Override Web management console port"),
                           QStringLiteral("port")),
        QCommandLineOption(QStringList() << QStringLiteral("group-id"),
                           QStringLiteral("Legacy single group id (used when no config file is found)"),
                           QStringLiteral("id")),
        QCommandLineOption(QStringList() << QStringLiteral("dispatch-token"),
                           QStringLiteral("Dispatch token handed out by the upper server; "
                                          "prefer SHAREPANEL_INTERMEDIATE_DISPATCH_TOKEN"),
                           QStringLiteral("token")),
        QCommandLineOption(QStringList() << QStringLiteral("client-port"),
                           QStringLiteral("Client ingress port"),
                           QStringLiteral("port")),
        QCommandLineOption(QStringList() << QStringLiteral("max-clients"),
                           QStringLiteral("Maximum concurrent members"),
                           QStringLiteral("count")),
        QCommandLineOption(QStringList() << QStringLiteral("db"),
                           QStringLiteral("SQLite group database path"),
                           QStringLiteral("path")),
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
                           QStringLiteral("PostgreSQL sslmode"),
                           QStringLiteral("mode")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-pool-size"),
                           QStringLiteral("PostgreSQL connection pool size"),
                           QStringLiteral("count")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-connect-timeout-ms"),
                           QStringLiteral("PostgreSQL connect timeout in milliseconds"),
                           QStringLiteral("ms")),
        QCommandLineOption(QStringList() << QStringLiteral("center-host"),
                           QStringLiteral("Central server host for cross group uplink"),
                           QStringLiteral("host")),
        QCommandLineOption(QStringList() << QStringLiteral("center-port"),
                           QStringLiteral("Central server port for cross group uplink"),
                           QStringLiteral("port")),
        QCommandLineOption(QStringList() << QStringLiteral("center-account"),
                           QStringLiteral("Group server account on the upper server"),
                           QStringLiteral("account")),
        QCommandLineOption(QStringList() << QStringLiteral("center-guid"),
                           QStringLiteral("Guid of the group server on the upper server"),
                           QStringLiteral("guid")),
        QCommandLineOption(QStringList() << QStringLiteral("center-name"),
                           QStringLiteral("Display name of the group server on the upper server"),
                           QStringLiteral("name")),
        QCommandLineOption(QStringList() << QStringLiteral("center-password"),
                           QStringLiteral("Group server password on the upper server; "
                                          "prefer SHAREPANEL_INTERMEDIATE_CENTER_PASSWORD"),
                           QStringLiteral("password")),
        QCommandLineOption(QStringList() << QStringLiteral("client-host"),
                           QStringLiteral("Ingress host reported to the upper server; "
                                          "prefer SHAREPANEL_INTERMEDIATE_CLIENT_HOST"),
                           QStringLiteral("host"), QStringLiteral("127.0.0.1")),
        QCommandLineOption(QStringList() << QStringLiteral("management-promotion"),
                           QStringLiteral("Authenticate as a management client and let "
                                          "the upper server promote it via group_servers")),
        QCommandLineOption(QStringList() << QStringLiteral("uplink"),
                           QStringLiteral("Enable cross group uplink to the central server"),
                           QStringLiteral("enabled")),
        QCommandLineOption(QStringList() << QStringLiteral("uplink-timeout-ms"),
                           QStringLiteral("Timeout of the uplink answer of the central server in milliseconds"),
                           QStringLiteral("ms")),
        QCommandLineOption(QStringList() << QStringLiteral("exchange"),
                           QStringLiteral("Exchange channel id served by this group server; may be repeated"),
                           QStringLiteral("id")),
        QCommandLineOption(QStringList() << QStringLiteral("exchange-type"),
                           QStringLiteral("Payload type accepted by the exchange channels; may be repeated"),
                           QStringLiteral("type")),
        QCommandLineOption(QStringList() << QStringLiteral("exchange-max-payload"),
                           QStringLiteral("Maximum payload size of the exchange channels in bytes"),
                           QStringLiteral("bytes")),
        QCommandLineOption(QStringList() << QStringLiteral("exchange-selector"),
                           QStringLiteral("Default target selector: primary, secondary or all_online"),
                           QStringLiteral("selector")),
        QCommandLineOption(QStringList() << QStringLiteral("exchange-rate-limit"),
                           QStringLiteral("Uplink rate limit of the exchange channels per minute"),
                           QStringLiteral("count")),
        QCommandLineOption(QStringList() << QStringLiteral("exchange-disabled"),
                           QStringLiteral("Configure the exchange channels as disabled"),
                           QStringLiteral("disabled")),
        QCommandLineOption(QStringList() << QStringLiteral("drain-self-test-ms"),
                           QStringLiteral("Drain the server and stop after this "
                                          "many milliseconds to verify the "
                                          "graceful shutdown"),
                           QStringLiteral("ms")),
    });
}

QString resolveConfigPath(QCommandLineParser& parser) {
    const QString explicitPath = optionValue(
        parser, "config", "SHAREPANEL_GROUP_SERVER_CONFIG", {});
    if (!explicitPath.isEmpty()) return explicitPath;
    const QStringList candidates = {
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("config/group-server.json")),
        QDir::current().filePath(QStringLiteral("config/group-server.json")),
        QDir::current().filePath(QStringLiteral("group-server.json")),
    };
    for (const QString& path : candidates) {
        if (QFileInfo::exists(path)) return path;
    }
    return {};
}

GroupServerConfig buildLegacyConfig(QCommandLineParser& parser, QString* error) {
    std::uint32_t groupId = 0;
    if (!optionUIntStrict(parser, "group-id",
                          "SHAREPANEL_INTERMEDIATE_GROUP_ID", 0, &groupId, error)) {
        return {};
    }
    if (groupId == 0) {
        *error = QStringLiteral("--group-id is required when no config file is present");
        return {};
    }
    quint16 clientPort = 0;
    if (!optionPortStrict(parser, "client-port",
                          "SHAREPANEL_INTERMEDIATE_CLIENT_PORT", 19100,
                          /*allowZero=*/false, &clientPort, error)) {
        return {};
    }
    quint16 centerPort = 0;
    if (!optionPortStrict(parser, "center-port",
                          "SHAREPANEL_INTERMEDIATE_CENTER_PORT", 0,
                          /*allowZero=*/true, &centerPort, error)) {
        return {};
    }
    const QString uplinkFlag = optionValue(parser, "uplink",
                                           "SHAREPANEL_INTERMEDIATE_UPLINK", {});
    const bool uplink = uplinkFlag.trimmed().toLower() == QLatin1String("true") ||
                        uplinkFlag.trimmed().toLower() == QLatin1String("1") ||
                        uplinkFlag.trimmed().toLower() == QLatin1String("yes");
    const QString promotionFlag = envOr("SHAREPANEL_INTERMEDIATE_MANAGEMENT_PROMOTION", {});
    const bool promotion =
        parser.isSet(QStringLiteral("management-promotion")) ||
        promotionFlag.trimmed().toLower() == QLatin1String("true") ||
        promotionFlag.trimmed().toLower() == QLatin1String("1") ||
        promotionFlag.trimmed().toLower() == QLatin1String("yes");

    const QString selector = optionValue(parser, "exchange-selector",
                                         "SHAREPANEL_INTERMEDIATE_EXCHANGE_SELECTOR",
                                         QStringLiteral("primary"));
    if (selector != QLatin1String("primary") &&
        selector != QLatin1String("secondary") &&
        selector != QLatin1String("all_online")) {
        *error = QStringLiteral("--exchange-selector must be primary, secondary or all_online");
        return {};
    }
    const std::size_t exchangeMaxPayload = optionSize(
        parser, "exchange-max-payload", "SHAREPANEL_INTERMEDIATE_EXCHANGE_MAX_PAYLOAD", 262144);
    const std::uint32_t exchangeRateLimit = optionUInt(
        parser, "exchange-rate-limit", "SHAREPANEL_INTERMEDIATE_EXCHANGE_RATE_LIMIT", 60);
    const bool channelsDisabled =
        optionValue(parser, "exchange-disabled", "SHAREPANEL_INTERMEDIATE_EXCHANGE_DISABLED", {})
            .trimmed().toLower() == QLatin1String("true");

    GroupServerConfig config;
    config.instanceName = QStringLiteral("sharepanel-group-server");
    config.sourcePath = QStringLiteral("<legacy-cli>");
    config.defaultDatabase.driver = optionValue(
        parser, "db-driver", "SHAREPANEL_DB_DRIVER", QStringLiteral("sqlite")).trimmed().toLower();
    config.defaultDatabase.sqlitePath = optionValue(
        parser, "db", "SHAREPANEL_DB",
        dataDirectory() + QStringLiteral("/sharepanel_groups.sqlite3"));
    config.defaultDatabase.pgHost = optionValue(
        parser, "pg-host", "SHAREPANEL_PG_HOST", QStringLiteral("127.0.0.1"));
    quint16 pgPort = 0;
    if (!optionPortStrict(parser, "pg-port", "SHAREPANEL_PG_PORT", 5432,
                          /*allowZero=*/false, &pgPort, error)) {
        return {};
    }
    config.defaultDatabase.pgPort = pgPort;
    config.defaultDatabase.pgDatabase = optionValue(
        parser, "pg-db", "SHAREPANEL_PG_DATABASE", QStringLiteral("sharepanel"));
    config.defaultDatabase.pgUser = optionValue(
        parser, "pg-user", "SHAREPANEL_PG_USER", {});
    config.defaultDatabase.pgPassword = qEnvironmentVariableIsSet("SHAREPANEL_DB_PASSWORD")
                                            ? qEnvironmentVariable("SHAREPANEL_DB_PASSWORD")
                                            : qEnvironmentVariable("SHAREPANEL_PG_PASSWORD");
    config.defaultDatabase.pgSslMode = optionValue(
        parser, "pg-sslmode", "SHAREPANEL_PG_SSLMODE", QStringLiteral("prefer"));
    config.defaultDatabase.pgPoolSize = optionUInt(
        parser, "pg-pool-size", "SHAREPANEL_PG_POOL_SIZE", 8);
    config.defaultDatabase.pgConnectTimeoutMs = optionUInt(
        parser, "pg-connect-timeout-ms", "SHAREPANEL_PG_CONNECT_TIMEOUT_MS", 5000);

    config.watchdog.timeoutMs = optionUInt(
        parser, "watchdog-timeout-ms", "SHAREPANEL_WATCHDOG_TIMEOUT_MS", 30000);
    config.watchdog.heartbeatMs = optionUInt(
        parser, "watchdog-heartbeat-ms", "SHAREPANEL_WATCHDOG_HEARTBEAT_MS", 1000);
    config.watchdog.dumpPath = optionValue(
        parser, "watchdog-dump", "SHAREPANEL_WATCHDOG_DUMP", {});
    qputenv("SHAREPANEL_WATCHDOG_TIMEOUT_MS",
            QByteArray::number(config.watchdog.timeoutMs));
    qputenv("SHAREPANEL_WATCHDOG_HEARTBEAT_MS",
            QByteArray::number(config.watchdog.heartbeatMs));
    if (!config.watchdog.dumpPath.isEmpty()) {
        qputenv("SHAREPANEL_WATCHDOG_DUMP", config.watchdog.dumpPath.toUtf8());
    }

    GroupConfig group;
    group.groupId = groupId;
    group.clientPort = clientPort;
    group.maxClients = static_cast<std::size_t>(optionUInt(
        parser, "max-clients", "SHAREPANEL_INTERMEDIATE_MAX_CLIENTS", 35));
    group.database = config.defaultDatabase;
    group.dispatchToken = optionValue(
        parser, "dispatch-token", "SHAREPANEL_INTERMEDIATE_DISPATCH_TOKEN", {});
    group.uplink.host = optionValue(parser, "center-host",
                                    "SHAREPANEL_INTERMEDIATE_CENTER_HOST", {});
    group.uplink.port = centerPort;
    group.uplink.enabled = uplink;
    group.uplink.managementPromotion = promotion;
    group.uplink.account = optionValue(parser, "center-account",
                                       "SHAREPANEL_INTERMEDIATE_CENTER_ACCOUNT", {});
    group.uplink.guid = optionValue(parser, "center-guid",
                                    "SHAREPANEL_INTERMEDIATE_CENTER_GUID", {});
    group.uplink.name = optionValue(parser, "center-name",
                                    "SHAREPANEL_INTERMEDIATE_CENTER_NAME", {});
    group.uplink.password = optionValue(parser, "center-password",
                                        "SHAREPANEL_INTERMEDIATE_CENTER_PASSWORD", {});
    group.uplink.clientHost = optionValue(parser, "client-host",
                                          "SHAREPANEL_INTERMEDIATE_CLIENT_HOST",
                                          QStringLiteral("127.0.0.1"));
    group.uplink.responseTimeoutMs = optionUInt(
        parser, "uplink-timeout-ms", "SHAREPANEL_INTERMEDIATE_UPLINK_TIMEOUT_MS", 5000);
    group.exchange.disabled = channelsDisabled;
    group.exchange.maxPayloadBytes = exchangeMaxPayload;
    group.exchange.selector = selector.toStdString();
    group.exchange.rateLimitPerMin = exchangeRateLimit;
    const QStringList exchanges = parser.values(QStringLiteral("exchange"));
    const QStringList exchangeTypes = parser.values(QStringLiteral("exchange-type"));
    for (const QString& exchange : exchanges) {
        ExchangeChannelConfig channel;
        channel.exchangeId = exchange;
        channel.enabled = !channelsDisabled;
        channel.maxPayloadBytes = exchangeMaxPayload;
        channel.defaultSelector = selector.toStdString();
        channel.rateLimitPerMin = exchangeRateLimit;
        for (const QString& type : exchangeTypes) {
            channel.allowedTypes.push_back(type.toStdString());
        }
        group.exchange.channels.push_back(std::move(channel));
    }
    config.groups.push_back(std::move(group));

    if (group.uplink.enabled && (group.uplink.host.isEmpty() || group.uplink.port == 0)) {
        *error = QStringLiteral("--uplink requires --center-host and --center-port");
        return {};
    }
    if (group.uplink.enabled && group.uplink.clientHost.isEmpty()) {
        *error = QStringLiteral("--client-host must not be empty when uplink is enabled");
        return {};
    }
    if (group.managementPromotion() &&
        (group.uplink.account.isEmpty() || group.uplink.guid.isEmpty() ||
         group.uplink.password.isEmpty())) {
        *error = QStringLiteral("--management-promotion requires --center-account, "
                                "--center-guid and --center-password");
        return {};
    }
    if (group.managementPromotion() && group.dispatchToken.isEmpty()) {
        *error = QStringLiteral("--management-promotion requires --dispatch-token");
        return {};
    }
    return config;
}

std::unique_ptr<QProcess> launchUi(const GroupServerConfig& config) {
    const QString name = QStringLiteral("group-management-ui")
#ifdef Q_OS_WIN
                         + QStringLiteral(".exe")
#endif
        ;
    const QString path = QDir(QCoreApplication::applicationDirPath()).filePath(name);
    if (!QFileInfo::exists(path)) {
        GroupManagementLog::instance().append(
            QStringLiteral("WARN"), QStringLiteral("UI"),
            QStringLiteral("desktop UI not found: %1 (Web console still available)")
                .arg(path));
        return nullptr;
    }
    auto process = std::make_unique<QProcess>();
    const QStringList args = {
        QStringLiteral("--host"), QStringLiteral("127.0.0.1"),
        QStringLiteral("--port"), QString::number(config.web.port),
    };
    if (!process->startDetached(path, args)) {
        GroupManagementLog::instance().append(
            QStringLiteral("WARN"), QStringLiteral("UI"),
            QStringLiteral("failed to start desktop UI: %1").arg(path));
        return nullptr;
    }
    GroupManagementLog::instance().append(
        QStringLiteral("INFO"), QStringLiteral("UI"),
        QStringLiteral("desktop UI started: %1 (Web %2)")
            .arg(path).arg(config.web.port));
    return process;
}

int runServer(QCoreApplication& app, QCommandLineParser& parser) {
    const QString configPath = resolveConfigPath(parser);
    GroupServerConfig config;
    if (!configPath.isEmpty()) {
        config = GroupServerConfigParser::loadFile(configPath);
        if (!config.ok()) {
            qCritical().noquote() << "config error:" << config.error;
            return 2;
        }
        qInfo().noquote() << "config loaded:" << configPath
                          << "groups=" << config.groups.size()
                          << "maxGroups=" << config.maxGroups;
    } else {
        QString argumentError;
        config = buildLegacyConfig(parser, &argumentError);
        if (!argumentError.isEmpty()) {
            qCritical().noquote() << argumentError;
            return 2;
        }
        if (!config.ok()) {
            qCritical().noquote() << config.error;
            return 2;
        }
    }

    if (parser.isSet(QStringLiteral("ui"))) {
        config.ui.enabled = true;
    }
    if (parser.isSet(QStringLiteral("web-port"))) {
        bool ok = false;
        const auto port = parser.value(QStringLiteral("web-port")).toUShort(&ok);
        if (!ok || port == 0) {
            qCritical() << "--web-port must be a valid non-zero port";
            return 2;
        }
        config.web.port = port;
        if (config.web.wsPort == 0 || config.web.wsPort == port + 1) {
            config.web.wsPort = static_cast<quint16>(port + 1);
        }
        config.ui.port = port;
    }

    GroupServerRegistry registry(config.maxGroups);
    GroupManagementWeb web(config.web, &registry, config);
    std::unique_ptr<QProcess> uiProcess;

    auto shutdown = [&]() {
        web.stop();
        registry.stopAll();
        if (uiProcess && uiProcess->state() != QProcess::NotRunning) {
            uiProcess->kill();
            uiProcess->waitForFinished(1000);
        }
        app.exit(kPlannedShutdownExitCode);
    };
    sc::supervisor::SupervisorControl::attach(
        app, [&shutdown](const QString&) { shutdown(); });

    if (!registry.startAll(config.groups).isEmpty()) {
        qCritical().noquote() << "failed to start groups";
        shutdown();
        return 3;
    }
    QString webError;
    if (!web.start(&webError)) {
        qCritical().noquote() << "start web console failed:" << webError;
        shutdown();
        return 3;
    }
    qInfo().noquote() << "group server ready instance=" << config.instanceName
                      << "groups=" << config.groups.size()
                      << "web=" << config.web.host << ":" << web.port()
                      << "ws=" << web.wsPort()
                      << "ui=" << (config.ui.enabled ? "enabled" : "disabled");
    for (const GroupConfig& group : config.groups) {
        qInfo().noquote() << "group thread group=" << group.groupId
                          << "clientPort=" << group.clientPort
                          << "uplink=" << (group.uplinkEnabled() ? 1 : 0)
                          << "db=" << group.database.driver;
    }
    if (config.ui.enabled) {
        uiProcess = launchUi(config);
    }

    auto* stopWatcher = new QTimer(&app);
    QObject::connect(stopWatcher, &QTimer::timeout, &app, [&app, stopWatcher, &shutdown]() {
        if (g_stopRequested == 0) return;
        g_stopRequested = 0;
        stopWatcher->stop();
        shutdown();
    });
    stopWatcher->start(250);

    sc::ProcessWatchdog::Options watchdogOptions;
    watchdogOptions.timeoutMs = static_cast<int>(config.watchdog.timeoutMs);
    watchdogOptions.heartbeatMs = static_cast<int>(config.watchdog.heartbeatMs);
    watchdogOptions.dumpPath = config.watchdog.dumpPath;
    watchdogOptions.serverName = QStringLiteral("分组通讯转接服务器");
    watchdogOptions.object = QStringLiteral("packet-relay-server");
    // Must outlive app.exec(); declared outside any inner scope.
    sc::ProcessWatchdog watchdog(watchdogOptions, &app);
    if (watchdogOptions.timeoutMs > 0) {
        watchdog.start();
        qInfo().noquote() << "watchdog enabled timeoutMs=" << watchdogOptions.timeoutMs;
    } else {
        qInfo().noquote() << "watchdog disabled";
    }

    const int selfTestMs = static_cast<int>(optionUInt(
        parser, "watchdog-self-test-ms", "SHAREPANEL_WATCHDOG_SELF_TEST_MS", 0));
    if (selfTestMs > 0) {
        QTimer::singleShot(500, &app, [selfTestMs]() {
            qInfo().noquote() << "watchdog self test: blocking the event loop for"
                              << selfTestMs << "ms";
            std::this_thread::sleep_for(std::chrono::milliseconds(selfTestMs));
        });
    }
    const int drainSelfTestMs = static_cast<int>(optionUInt(
        parser, "drain-self-test-ms", "SHAREPANEL_DRAIN_SELF_TEST_MS", 0));
    if (drainSelfTestMs > 0) {
        QTimer::singleShot(drainSelfTestMs, &app, [&shutdown]() {
            qInfo().noquote() << "drain self test: stopping the server on purpose";
            shutdown();
        });
    }
    return app.exec();
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("SharePanel"));
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-group-server"));
    QCoreApplication::setApplicationVersion(QStringLiteral("2.0.0"));
    installStopSignalHandlers();

    QCommandLineParser parser;
    configureParser(&parser);
    parser.process(app);

    return runServer(app, parser);
}
