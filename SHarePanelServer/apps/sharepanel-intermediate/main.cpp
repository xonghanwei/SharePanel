#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QEventLoop>
#include <QStandardPaths>
#include <QStringList>
#include <QTimer>

#include <chrono>
#include <csignal>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "SharePanel/GroupServerBase/GroupServerLogBase.h"
#include "SharePanel/GroupServerBase/GroupServerUnit.h"
#include "SharePanel/Runtime/ProcessWatchdog.h"
#include "SharePanel/SDK/SharePanelServerSdk.h"

namespace {

using namespace sc;
using namespace sc::sdk;

// Gateway management platform's embedded group server identity. Shares the
// common GroupServerUnit base with the group and AV-management server types,
// while remaining a separate process with its own identity and duties.
class GatewayManagementGroupUnit final
    : public sc::groupserver::GroupServerUnit {
public:
    explicit GatewayManagementGroupUnit(std::uint32_t groupId, quint16 clientPort)
        : sc::groupserver::GroupServerUnit(
              sc::groupserver::GroupServerIdentity::GatewayManagement, groupId,
              QStringLiteral("gateway-management-%1").arg(groupId)),
          clientPort_(clientPort) {}

    void markReady() {
        markStarted();
        setReady(true);
    }
    void markStopped() { setReady(false); }
    void markFailed(const QString& error) { setError(error); }

private:
    QJsonObject statusExtras() const override {
        return {{QStringLiteral("clientPort"), clientPort_}};
    }

    quint16 clientPort_;
};

volatile sig_atomic_t g_stopRequested = 0;

// Exit code of a planned shutdown: the process was asked to stop and drained
// itself. It is not zero, so that a supervisor can tell a stopped service
// from a finished job, and it is not the watchdog code 70, so that a planned
// stop is not counted as a crash.
constexpr int kPlannedShutdownExitCode = 75;

// The upper server is told that the instance goes offline; the answer has to
// arrive quickly, because the process stops right afterwards.
constexpr int kOfflineNoticeTimeoutMs = 2000;

void stopSignalHandler(int) {
    g_stopRequested = 1;
}

void installStopSignalHandlers() {
    std::signal(SIGINT, stopSignalHandler);
    std::signal(SIGTERM, stopSignalHandler);
}

// Stops the intermediate server in the order the design asks for:
//
//   1. tell the upper server that this instance goes offline, so that it
//      stops dispatching new members to it;
//   2. disconnect the members and release the listening socket;
//   3. exit with the code of a planned shutdown.
void drainAndStop(QCoreApplication& app, IntermediateServerHandle* server) {
    if (!server || !*server) {
        app.exit(kPlannedShutdownExitCode);
        return;
    }

    QEventLoop loop;
    server->notifyOffline([&loop](bool ok, const std::string& error) {
        qInfo().noquote() << "offline notice answered ok=" << ok
                          << "error=" << QString::fromStdString(error);
        loop.quit();
    });
    QTimer::singleShot(kOfflineNoticeTimeoutMs, &loop, [&loop]() {
        qWarning().noquote() << "offline notice timed out";
        loop.quit();
    });
    loop.exec();

    // Closing the server disconnects the members and releases the port.
    server->close();
    app.exit(kPlannedShutdownExitCode);
}

void installStopWatcher(QCoreApplication& app, IntermediateServerHandle* server) {
    auto* timer = new QTimer(&app);
    QObject::connect(timer, &QTimer::timeout, &app, [&app, server, timer]() {
        if (g_stopRequested == 0) {
            return;
        }
        // The drain runs once, even when the signal arrives twice.
        g_stopRequested = 0;
        timer->stop();
        drainAndStop(app, server);
    });
    timer->start(250);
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

quint16 optionPort(QCommandLineParser& parser,
                   const char* name,
                   const char* envName,
                   quint16 fallback) {
    bool ok = false;
    const QString raw = optionValue(parser, name, envName, {});
    if (raw.isEmpty()) {
        return fallback;
    }
    const auto value = raw.toUShort(&ok);
    return ok && value != 0 ? static_cast<quint16>(value) : fallback;
}

// Parses a value that the operator supplied explicitly.
//
// optionPort() replaces an invalid value with the default, which hides typos
// and makes the "must not be zero" checks unreachable: an explicit
// "--client-port 0" silently started the server on the default port instead of
// being reported. Here an explicitly given value has to be valid, otherwise
// the caller reports it and the process exits.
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

// Same contract as optionPortStrict() for unsigned counters.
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
    if (raw.isEmpty()) {
        return fallback;
    }
    const auto value = raw.toULong(&ok);
    return ok ? static_cast<std::uint32_t>(value) : fallback;
}

std::size_t optionSize(QCommandLineParser& parser,
                       const char* name,
                       const char* envName,
                       std::size_t fallback) {
    bool ok = false;
    const QString raw = optionValue(parser, name, envName, {});
    if (raw.isEmpty()) {
        return fallback;
    }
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
        QStringLiteral("SharePanel intermediate server (中间服务器) for one group"));
    parser->addHelpOption();
    parser->addVersionOption();

    parser->addOptions({
        QCommandLineOption(QStringList() << QStringLiteral("group-id"),
                           QStringLiteral("Group id served by this intermediate server"),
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
                           QStringLiteral("Intermediate server account on the central server"),
                           QStringLiteral("account")),
        QCommandLineOption(QStringList() << QStringLiteral("center-guid"),
                           QStringLiteral("Guid of the intermediate server on the central server"),
                           QStringLiteral("guid")),
        QCommandLineOption(QStringList() << QStringLiteral("center-name"),
                           QStringLiteral("Display name of the intermediate server on the central server"),
                           QStringLiteral("name")),
        QCommandLineOption(QStringList() << QStringLiteral("center-password"),
                           QStringLiteral("Intermediate server password on the central server; "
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
                           QStringLiteral("Exchange channel id served by this intermediate server; may be repeated"),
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
        QCommandLineOption(QStringList() << QStringLiteral("watchdog-timeout-ms"),
                           QStringLiteral("End the process when the event loop is stuck "
                                          "for this many milliseconds; 0 disables the watchdog"),
                           QStringLiteral("ms"), QStringLiteral("30000")),
        QCommandLineOption(QStringList() << QStringLiteral("watchdog-dump"),
                           QStringLiteral("File the watchdog writes the diagnosis to"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("watchdog-self-test-ms"),
                           QStringLiteral("Block the event loop for this many "
                                          "milliseconds to verify the watchdog; "
                                          "the process is expected to end itself"),
                           QStringLiteral("ms")),
        QCommandLineOption(QStringList() << QStringLiteral("drain-self-test-ms"),
                           QStringLiteral("Drain the server and stop after this "
                                          "many milliseconds to verify the "
                                          "graceful shutdown; the process is "
                                          "expected to end itself"),
                           QStringLiteral("ms")),
    });
}

int runIntermediateServer(QCoreApplication& app, QCommandLineParser& parser) {
    QString argumentError;
    std::uint32_t groupId = 0;
    if (!optionUIntStrict(parser, "group-id",
                          "SHAREPANEL_INTERMEDIATE_GROUP_ID", 0, &groupId,
                          &argumentError)) {
        qCritical().noquote() << argumentError;
        return 2;
    }
    if (groupId == 0) {
        qCritical() << "--group-id is required";
        return 2;
    }

    quint16 clientPort = 0;
    if (!optionPortStrict(parser, "client-port",
                          "SHAREPANEL_INTERMEDIATE_CLIENT_PORT", 19100,
                          /*allowZero=*/false, &clientPort, &argumentError)) {
        qCritical().noquote() << argumentError;
        return 2;
    }

    const QString defaultDir = dataDirectory();
    const QString dbPath = optionValue(parser, "db", "SHAREPANEL_DB",
                                       defaultDir + QStringLiteral("/sharepanel_groups.sqlite3"));

    IntermediateServerOptions options;
    options.groupId = groupId;
    options.clientPort = clientPort;
    options.maxClientCount = static_cast<std::size_t>(
        optionUInt(parser, "max-clients", "SHAREPANEL_INTERMEDIATE_MAX_CLIENTS", 35));

    options.groupServer.enabled = true;
    options.groupServer.databasePath = toStd(dbPath);
    options.groupServer.databaseDriver = toStd(
        optionValue(parser, "db-driver", "SHAREPANEL_DB_DRIVER",
                    QStringLiteral("sqlite")).trimmed().toLower());
    options.groupServer.postgres.host = toStd(
        optionValue(parser, "pg-host", "SHAREPANEL_PG_HOST",
                    QStringLiteral("127.0.0.1")));
    quint16 pgPort = 0;
    if (!optionPortStrict(parser, "pg-port", "SHAREPANEL_PG_PORT", 5432,
                          /*allowZero=*/false, &pgPort, &argumentError)) {
        qCritical().noquote() << argumentError;
        return 2;
    }
    options.groupServer.postgres.port = pgPort;
    options.groupServer.postgres.databaseName = toStd(
        optionValue(parser, "pg-db", "SHAREPANEL_PG_DATABASE",
                    QStringLiteral("sharepanel")));
    options.groupServer.postgres.user = toStd(
        optionValue(parser, "pg-user", "SHAREPANEL_PG_USER", {}));
    options.groupServer.postgres.password = toStd(
        qEnvironmentVariableIsSet("SHAREPANEL_DB_PASSWORD")
            ? qEnvironmentVariable("SHAREPANEL_DB_PASSWORD")
            : qEnvironmentVariable("SHAREPANEL_PG_PASSWORD"));
    options.groupServer.postgres.sslMode = toStd(
        optionValue(parser, "pg-sslmode", "SHAREPANEL_PG_SSLMODE",
                    QStringLiteral("prefer")));
    options.groupServer.postgres.poolSize = static_cast<std::uint32_t>(
        optionUInt(parser, "pg-pool-size", "SHAREPANEL_PG_POOL_SIZE", 8));
    options.groupServer.postgres.connectTimeoutMs =
        optionUInt(parser, "pg-connect-timeout-ms",
                   "SHAREPANEL_PG_CONNECT_TIMEOUT_MS", 5000);

    options.dispatchToken = toStd(
        optionValue(parser, "dispatch-token", "SHAREPANEL_INTERMEDIATE_DISPATCH_TOKEN", {}));

    const QString centerHost = optionValue(parser, "center-host",
                                           "SHAREPANEL_INTERMEDIATE_CENTER_HOST", {});
    quint16 centerPort = 0;
    if (!optionPortStrict(parser, "center-port",
                          "SHAREPANEL_INTERMEDIATE_CENTER_PORT", 0,
                          /*allowZero=*/true, &centerPort, &argumentError)) {
        qCritical().noquote() << argumentError;
        return 2;
    }
    const QString uplinkFlag = optionValue(parser, "uplink",
                                           "SHAREPANEL_INTERMEDIATE_UPLINK", {});
    options.uplinkEnabled = uplinkFlag.trimmed().toLower() == QStringLiteral("true") ||
                            uplinkFlag.trimmed().toLower() == QStringLiteral("1") ||
                            uplinkFlag.trimmed().toLower() == QStringLiteral("yes");
    options.centerHost = toStd(centerHost);
    options.centerPort = centerPort;
    options.centerAccount = toStd(
        optionValue(parser, "center-account", "SHAREPANEL_INTERMEDIATE_CENTER_ACCOUNT", {}));
    options.centerGuid = toStd(
        optionValue(parser, "center-guid", "SHAREPANEL_INTERMEDIATE_CENTER_GUID", {}));
    options.centerName = toStd(
        optionValue(parser, "center-name", "SHAREPANEL_INTERMEDIATE_CENTER_NAME", {}));
    options.centerPassword = toStd(
        optionValue(parser, "center-password",
                    "SHAREPANEL_INTERMEDIATE_CENTER_PASSWORD", {}));
    options.centerClientHost = toStd(
        optionValue(parser, "client-host",
                    "SHAREPANEL_INTERMEDIATE_CLIENT_HOST",
                    QStringLiteral("127.0.0.1")));

    const QString promotionFlag = QString::fromUtf8(
        qgetenv("SHAREPANEL_INTERMEDIATE_MANAGEMENT_PROMOTION"));
    const bool managementPromotion =
        parser.isSet(QStringLiteral("management-promotion")) ||
        promotionFlag.trimmed().toLower() == QStringLiteral("true") ||
        promotionFlag.trimmed().toLower() == QStringLiteral("1") ||
        promotionFlag.trimmed().toLower() == QStringLiteral("yes");
    options.centerAuthRole = managementPromotion ? std::string{}
                                                 : std::string{"group_server"};

    if (options.uplinkEnabled && (options.centerHost.empty() || options.centerPort == 0)) {
        qCritical() << "--uplink requires --center-host and --center-port";
        return 2;
    }
    if (options.uplinkEnabled && options.centerClientHost.empty()) {
        qCritical() << "--client-host must not be empty when uplink is enabled";
        return 2;
    }
    if (managementPromotion &&
        (options.centerAccount.empty() || options.centerGuid.empty() ||
         options.centerPassword.empty())) {
        qCritical() << "--management-promotion requires --center-account, "
                       "--center-guid and --center-password";
        return 2;
    }
    if (managementPromotion && options.dispatchToken.empty()) {
        qCritical() << "--management-promotion requires --dispatch-token";
        return 2;
    }

    options.uplinkResponseTimeoutMs = optionUInt(
        parser, "uplink-timeout-ms", "SHAREPANEL_INTERMEDIATE_UPLINK_TIMEOUT_MS", 5000);

    // The exchange channels are the local copy of the channel configuration
    // of the central server.
    const QStringList exchanges = parser.values(QStringLiteral("exchange"));
    const QStringList exchangeTypes = parser.values(QStringLiteral("exchange-type"));
    const QString selector = optionValue(parser, "exchange-selector",
                                         "SHAREPANEL_INTERMEDIATE_EXCHANGE_SELECTOR",
                                         QStringLiteral("primary"));
    const bool selectorValid =
        selector == QLatin1String("primary") ||
        selector == QLatin1String("secondary") ||
        selector == QLatin1String("all_online");
    if (!selectorValid) {
        qCritical() << "--exchange-selector must be primary, secondary or all_online";
        return 2;
    }

    const bool channelsDisabled =
        optionValue(parser, "exchange-disabled", "SHAREPANEL_INTERMEDIATE_EXCHANGE_DISABLED", {})
            .trimmed()
            .toLower() == QStringLiteral("true");

    const std::size_t exchangeMaxPayload =
        optionSize(parser, "exchange-max-payload",
                   "SHAREPANEL_INTERMEDIATE_EXCHANGE_MAX_PAYLOAD", 262144);
    const std::uint32_t exchangeRateLimit =
        optionUInt(parser, "exchange-rate-limit",
                   "SHAREPANEL_INTERMEDIATE_EXCHANGE_RATE_LIMIT", 60);
    options.maxPayloadBytes = exchangeMaxPayload;

    for (const auto& exchange : exchanges) {
        IntermediateExchangeChannelOptions channel;
        channel.exchangeId = exchange.toStdString();
        channel.enabled = !channelsDisabled;
        for (const auto& type : exchangeTypes) {
            channel.allowedTypes.push_back(type.toStdString());
        }
        channel.maxPayloadBytes = exchangeMaxPayload;
        channel.defaultSelector = selector.toStdString();
        channel.rateLimitPerMin = exchangeRateLimit;
        options.exchangeChannels.push_back(std::move(channel));
    }

    GatewayManagementGroupUnit unit(groupId, clientPort);
    IntermediateServerHandle server;
    const auto result = SharePanelServerSdk::startIntermediateServer(options, &server);
    if (!result.ok()) {
        unit.markFailed(QString::fromStdString(result.message));
        qCritical().noquote() << "start intermediate server failed:"
                              << QString::fromStdString(result.message);
        sc::groupserver::GroupServerLogBase::forIdentity(unit.identity())
            .append(QStringLiteral("ERROR"), QStringLiteral("GatewayManagement"),
                    QString::fromStdString(result.message));
        return 3;
    }
    unit.markReady();
    sc::groupserver::GroupServerLogBase::forIdentity(unit.identity())
        .append(QStringLiteral("INFO"), QStringLiteral("GatewayManagement"),
                QStringLiteral("group=%1 clientPort=%2 ready identity=%3")
                    .arg(groupId).arg(clientPort).arg(unit.identityName()));

    qInfo().noquote() << "intermediate server ready identity=" << unit.identityName()
                      << "group=" << groupId
                      << "clientPort=" << clientPort
                      << "db=" << dbPath;
    if (options.uplinkEnabled) {
        qInfo().noquote() << "cross group uplink enabled center="
                          << centerHost << ":" << centerPort;
    } else {
        qInfo().noquote() << "cross group uplink disabled";
    }
    for (const auto& channel : options.exchangeChannels) {
        qInfo().noquote() << "exchange channel"
                          << QString::fromStdString(channel.exchangeId)
                          << "enabled=" << channel.enabled
                          << "selector=" << QString::fromStdString(channel.defaultSelector)
                          << "rateLimitPerMin=" << channel.rateLimitPerMin;
    }

    installStopWatcher(app, &server);

    // The watchdog watches the event loop from a thread that takes no lock of
    // the application: a group server that hangs would otherwise keep its
    // pid and its listening socket and would never be noticed.
    ProcessWatchdog::Options watchdogOptions;
    watchdogOptions.timeoutMs = optionUInt(
        parser, "watchdog-timeout-ms", "SHAREPANEL_WATCHDOG_TIMEOUT_MS", 30000);
    watchdogOptions.dumpPath = optionValue(
        parser, "watchdog-dump", "SHAREPANEL_WATCHDOG_DUMP", {});
    // The watchdog has to outlive the whole run: it is declared here and not
    // inside a block, otherwise it would be destroyed before the event loop
    // even starts.
    ProcessWatchdog watchdog(watchdogOptions, &app);
    if (watchdogOptions.timeoutMs > 0) {
        watchdog.start();
        qInfo().noquote() << "watchdog enabled timeoutMs="
                          << watchdogOptions.timeoutMs;
    } else {
        qInfo().noquote() << "watchdog disabled";
    }
    // The self test blocks the event loop on purpose, while the server is
    // already listening: the clients can connect but get no answer, which is
    // exactly the failure the watchdog has to notice.
    const int selfTestMs = static_cast<int>(optionUInt(
        parser, "watchdog-self-test-ms", "SHAREPANEL_WATCHDOG_SELF_TEST_MS", 0));
    if (selfTestMs > 0) {
        QTimer::singleShot(500, &app, [selfTestMs]() {
            qInfo().noquote() << "watchdog self test: blocking the event loop for"
                              << selfTestMs << "ms";
            std::this_thread::sleep_for(std::chrono::milliseconds(selfTestMs));
        });
    }

    // The drain self test stops the server the way an operator would: it
    // notifies the upper server, disconnects the members and ends the process
    // with the code of a planned shutdown. Windows cannot deliver a console
    // control event to a process that runs in the background, so the graceful
    // path needs an explicit trigger to be verified on every platform.
    const int drainSelfTestMs = static_cast<int>(optionUInt(
        parser, "drain-self-test-ms", "SHAREPANEL_DRAIN_SELF_TEST_MS", 0));
    if (drainSelfTestMs > 0) {
        QTimer::singleShot(drainSelfTestMs, &app, [&app, &server, &unit]() {
            qInfo().noquote() << "drain self test: stopping the server on purpose";
            unit.markStopped();
            drainAndStop(app, &server);
        });
    }
    return app.exec();
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("SharePanel"));
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-intermediate"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));
    installStopSignalHandlers();

    QCommandLineParser parser;
    configureParser(&parser);
    parser.process(app);

    return runIntermediateServer(app, parser);
}
