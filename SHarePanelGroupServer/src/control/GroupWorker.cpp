#include "control/GroupWorker.h"

#include "control/GroupManagementLog.h"

#include <QDateTime>
#include <QEventLoop>
#include <QTimer>

#include "SharePanel/Group/GroupSharedState.h"
#include "SharePanel/Runtime/SoftwareWatchdog.h"
#include "SharePanel/SDK/SharePanelServerSdk.h"

#include <chrono>
#include <string>
#include <utility>

namespace spgs {

namespace {

using namespace sc;
using namespace sc::sdk;

std::string toStd(const QString& value) {
    return value.toStdString();
}

IntermediateServerOptions buildIntermediateOptions(const GroupConfig& config) {
    IntermediateServerOptions options;
    options.groupId = config.groupId;
    options.clientPort = config.clientPort;
    options.maxClientCount = config.maxClients;
    options.dispatchToken = toStd(config.dispatchToken);

    options.groupServer.enabled = true;
    options.groupServer.databasePath = toStd(config.database.sqlitePath);
    options.groupServer.databaseDriver = toStd(config.database.driver);
    // Keep sessions isolated between groups hosted in the same process.
    options.groupServer.sharedState = std::make_shared<GroupSharedState>();
    options.groupServer.postgres.host = toStd(config.database.pgHost);
    options.groupServer.postgres.port = config.database.pgPort;
    options.groupServer.postgres.databaseName = toStd(config.database.pgDatabase);
    options.groupServer.postgres.user = toStd(config.database.pgUser);
    options.groupServer.postgres.password = toStd(config.database.pgPassword);
    options.groupServer.postgres.sslMode = toStd(config.database.pgSslMode);
    options.groupServer.postgres.poolSize = config.database.pgPoolSize;
    options.groupServer.postgres.connectTimeoutMs = config.database.pgConnectTimeoutMs;

    options.uplinkEnabled = config.uplinkEnabled();
    options.centerHost = toStd(config.uplink.host);
    options.centerPort = config.uplink.port;
    options.centerAccount = toStd(config.uplink.account);
    options.centerGuid = toStd(config.uplink.guid);
    options.centerName = toStd(config.uplink.name);
    options.centerPassword = toStd(config.uplink.password);
    options.centerClientHost = toStd(config.uplink.clientHost);
    options.centerAuthRole = config.managementPromotion() ? std::string{}
                                                          : std::string{"group_server"};
    options.uplinkResponseTimeoutMs = config.uplink.responseTimeoutMs;
    options.maxPayloadBytes = config.exchange.maxPayloadBytes;
    for (const auto& channel : config.exchange.channels) {
        IntermediateExchangeChannelOptions sdkChannel;
        sdkChannel.exchangeId = toStd(channel.exchangeId);
        sdkChannel.enabled = channel.enabled && !config.exchange.disabled;
        sdkChannel.maxPayloadBytes = channel.maxPayloadBytes;
        sdkChannel.defaultSelector = channel.defaultSelector;
        sdkChannel.allowedTypes.assign(channel.allowedTypes.begin(),
                                       channel.allowedTypes.end());
        sdkChannel.rateLimitPerMin = channel.rateLimitPerMin;
        options.exchangeChannels.push_back(std::move(sdkChannel));
    }
    return options;
}

QJsonObject statsToJson(const IntermediateServerStats& stats) {
    QJsonObject object;
    object.insert(QStringLiteral("clientCount"), static_cast<qint64>(stats.clientCount));
    object.insert(QStringLiteral("maxClientCount"), static_cast<qint64>(stats.maxClientCount));
    object.insert(QStringLiteral("memberCount"), static_cast<qint64>(stats.memberCount));
    object.insert(QStringLiteral("uplinkConnected"), stats.uplinkConnected);
    object.insert(QStringLiteral("groupDeliveries"), static_cast<qint64>(stats.groupDeliveries));
    object.insert(QStringLiteral("groupDeliveryFailures"),
                  static_cast<qint64>(stats.groupDeliveryFailures));
    object.insert(QStringLiteral("uplinkPublished"), static_cast<qint64>(stats.uplinkPublished));
    object.insert(QStringLiteral("uplinkRejected"), static_cast<qint64>(stats.uplinkRejected));
    object.insert(QStringLiteral("uplinkFailed"), static_cast<qint64>(stats.uplinkFailed));
    return object;
}

} // namespace

GroupWorker::GroupWorker(const GroupConfig& config)
    : sc::groupserver::GroupServerUnit(kIdentity, config.groupId, config.name),
      config_(config) {}

GroupWorker::~GroupWorker() {
    stop();
}

bool GroupWorker::start() {
    if (thread_.joinable()) return false;
    stopRequested_ = false;
    setReady(false);
    thread_ = std::thread(&GroupWorker::run, this);
    return true;
}

void GroupWorker::stop() {
    if (!thread_.joinable()) return;
    stopRequested_ = true;
    thread_.join();
}

QJsonObject GroupWorker::statusExtras() const {
    QJsonObject object;
    object.insert(QStringLiteral("clientPort"), config_.clientPort);
    object.insert(QStringLiteral("dispatchToken"), config_.dispatchToken);
    object.insert(QStringLiteral("dbDriver"), config_.database.driver);
    object.insert(QStringLiteral("db"), config_.database.driver == QLatin1String("sqlite")
                                            ? config_.database.sqlitePath
                                            : config_.database.pgDatabase);
    object.insert(QStringLiteral("uplinkEnabled"), config_.uplinkEnabled());
    object.insert(QStringLiteral("managementPromotion"), config_.managementPromotion());
    object.insert(QStringLiteral("centerHost"), config_.uplink.host);
    object.insert(QStringLiteral("centerPort"), config_.uplink.port);
    object.insert(QStringLiteral("centerAccount"), config_.uplink.account);
    object.insert(QStringLiteral("centerGuid"), config_.uplink.guid);
    object.insert(QStringLiteral("clientHost"), config_.uplink.clientHost);
    return object;
}

void GroupWorker::run() {
    const QString source = QStringLiteral("group-%1").arg(config_.groupId);
    QEventLoop loop;
    // A per-group watchdog protects this thread's event loop independently of
    // the main thread: a stuck group cannot silently keep its port open.
    sc::ProcessWatchdog::Options watchdogOptions;
    watchdogOptions.timeoutMs = sc::detail::envInt(
        QStringLiteral("SHAREPANEL_WATCHDOG_TIMEOUT_MS"), 30000);
    watchdogOptions.heartbeatMs = static_cast<int>(sc::detail::envInt(
        QStringLiteral("SHAREPANEL_WATCHDOG_HEARTBEAT_MS"), 1000));
    watchdogOptions.dumpPath = sc::detail::envString(
        QStringLiteral("SHAREPANEL_WATCHDOG_DUMP"), QString());
    watchdogOptions.serverName = QStringLiteral("分组通讯转接服务器");
    watchdogOptions.object = source;
    sc::ProcessWatchdog watchdog(watchdogOptions, &loop);
    if (watchdogOptions.timeoutMs > 0) {
        watchdog.start();
    }
    IntermediateServerHandle server;
    const auto options = buildIntermediateOptions(config_);
    const auto result = SharePanelServerSdk::startIntermediateServer(options, &server);
    if (!result.ok()) {
        const QString message = QString::fromStdString(result.message);
        setError(message);
        GroupManagementLog::instance().append(QStringLiteral("ERROR"), source,
                                              QStringLiteral("start failed: %1").arg(message));
        loop.quit();
        return;
    }

    markStarted();
    setReady(true);
    GroupManagementLog::instance().append(
        QStringLiteral("INFO"), source,
        QStringLiteral("ready group=%1 clientPort=%2 db=%3 uplink=%4")
            .arg(config_.groupId).arg(config_.clientPort)
            .arg(config_.database.driver == QLatin1String("sqlite")
                     ? config_.database.sqlitePath
                     : config_.database.pgDatabase)
            .arg(config_.uplinkEnabled() ? 1 : 0));

    QTimer ticker(&loop);
    QObject::connect(&ticker, &QTimer::timeout, &loop, [this, &loop, &ticker, &server]() {
        if (!stopRequested_.load()) {
            setStats(statsToJson(server.stats()));
            return;
        }
        ticker.stop();
        setReady(false);
        const QString sourceName = QStringLiteral("group-%1").arg(config_.groupId);
        GroupManagementLog::instance().append(
            QStringLiteral("INFO"), sourceName, QStringLiteral("draining: notify offline"));

        QEventLoop drainLoop;
        server.notifyOffline([&drainLoop, &sourceName](bool ok, const std::string& error) {
            GroupManagementLog::instance().append(
                QStringLiteral("INFO"), sourceName,
                QStringLiteral("offline notice answered ok=%1 error=%2")
                    .arg(ok ? 1 : 0).arg(QString::fromStdString(error)));
            drainLoop.quit();
        });
        QTimer::singleShot(2000, &drainLoop, [&drainLoop, &sourceName]() {
            GroupManagementLog::instance().append(
                QStringLiteral("WARN"), sourceName, QStringLiteral("offline notice timed out"));
            drainLoop.quit();
        });
        drainLoop.exec();
        server.close();
        GroupManagementLog::instance().append(
            QStringLiteral("INFO"), sourceName, QStringLiteral("stopped"));
        loop.quit();
    });
    ticker.start(250);
    loop.exec();
}

} // namespace spgs
