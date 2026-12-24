// SharePanel player group server / playback management platform.
//
// Dual identity in one process:
//   1. SharePanel group server (= intermediate server) embedded through
//      SharePanelServerSdk, registered via the management-promotion rule
//      (management role + group_servers binding), same as the gateway
//      management platform;
//   2. Player synchronization service / playback management platform, driven
//      by the SyncPlayer core on a Qt6 TCP data plane.
//
// One process can host 1..N isolated RoomManagers (config.rooms[]), each with
// its own uplinked group server, room state machine, command arbiter and
// playback control port. Legacy single-group configs remain fully supported.
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QHostAddress>
#include <QTcpServer>
#include <QTimer>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include "SharePanel/Runtime/SoftwareWatchdog.h"
#include "SharePanel/Supervisor/SupervisorControl.h"
#include "SharePanel/Web/DrogonUpgradeOptions.h"
#include "config/JsonConfig.h"
#include "config/RoomManagerConfig.h"
#include "control/MonitorWeb.h"
#include "control/RoomManagerRegistry.h"
#include "syncplayer/lighting/LightingAssetStore.h"
#include "syncplayer/lighting/LightingBindingStore.h"
#include "transport/PlayerTcpServer.h"

using namespace syncplayer;

namespace {

using spgs::config::optionUInt;
using spgs::config::optionValue;

volatile sig_atomic_t g_stopRequested = 0;
constexpr int kPlannedShutdownExitCode = 75;
constexpr int kOfflineNoticeTimeoutMs = 2000;

void stopSignalHandler(int)
{
    g_stopRequested = 1;
}

void configureParser(QCommandLineParser* parser)
{
    parser->setApplicationDescription(
        QStringLiteral("SharePanel player group server / playback management platform"));
    parser->addHelpOption();
    parser->addVersionOption();
    sc::addSoftwareWatchdogOptions(*parser);
    parser->addOptions({
        {QStringLiteral("config"),
         QStringLiteral("JSON config file (account/password/guid and server options); "
                        "prefer SHAREPANEL_PLAYER_GS_CONFIG"),
         QStringLiteral("file")},
        {QStringLiteral("player-port"),
         QStringLiteral("Player data plane TCP port"),
         QStringLiteral("port"), QStringLiteral("9100")},
        {QStringLiteral("data-root"),
         QStringLiteral("Runtime data directory"),
         QStringLiteral("dir")},
        {QStringLiteral("media-base-dir"),
         QStringLiteral("Directory under data-root containing room media roots (default: media)"),
         QStringLiteral("dir")},
        {QStringLiteral("lighting-dir"),
         QStringLiteral("Lighting assets directory"),
         QStringLiteral("dir")},
        {QStringLiteral("state-db"),
         QStringLiteral("Room state database file"),
         QStringLiteral("file")},
        {QStringLiteral("group-id"),
         QStringLiteral("Group id served by the embedded SharePanel group server"),
         QStringLiteral("id")},
        {QStringLiteral("client-port"),
         QStringLiteral("SharePanel group member ingress port"),
         QStringLiteral("port"), QStringLiteral("19100")},
        {QStringLiteral("control-port"),
         QStringLiteral("Playback management control port (line-delimited JSON)"),
         QStringLiteral("port"), QStringLiteral("9201")},
        {QStringLiteral("expected-players"),
         QStringLiteral("Minimum player acknowledgements expected per command "
                        "(0 = current connected member count)"),
         QStringLiteral("count"), QStringLiteral("0")},
        {QStringLiteral("unit-id"),
         QStringLiteral("Modbus device address (1..255) converted from group id; "
                        "0 accepts any unit id"),
         QStringLiteral("id"), QStringLiteral("0")},
        {QStringLiteral("group-id-base"),
         QStringLiteral("Base for group id -> device address conversion "
                        "(1001->1, 1002->2 by default)"),
         QStringLiteral("id"), QStringLiteral("1000")},
        {QStringLiteral("primary-guid"),
         QStringLiteral("Primary player GUID referenced by the device address"),
         QStringLiteral("guid"), QStringLiteral("guid-primary-player")},
        {QStringLiteral("dispatch-token"),
         QStringLiteral("Dispatch token handed out by the upper server; "
                        "prefer SHAREPANEL_INTERMEDIATE_DISPATCH_TOKEN"),
         QStringLiteral("token")},
        {QStringLiteral("db"),
         QStringLiteral("SQLite group database path; prefer SHAREPANEL_DB"),
         QStringLiteral("path")},
        {QStringLiteral("db-driver"),
         QStringLiteral("Group directory driver: sqlite (default) or postgres; "
                        "prefer SHAREPANEL_DB_DRIVER"),
         QStringLiteral("driver"), QStringLiteral("sqlite")},
        {QStringLiteral("pg-host"),
         QStringLiteral("PostgreSQL host; prefer SHAREPANEL_PG_HOST"),
         QStringLiteral("host"), QStringLiteral("127.0.0.1")},
        {QStringLiteral("pg-port"),
         QStringLiteral("PostgreSQL port; prefer SHAREPANEL_PG_PORT"),
         QStringLiteral("port"), QStringLiteral("5432")},
        {QStringLiteral("pg-db"),
         QStringLiteral("PostgreSQL database; prefer SHAREPANEL_PG_DATABASE"),
         QStringLiteral("db"), QStringLiteral("sharepanel")},
        {QStringLiteral("pg-user"),
         QStringLiteral("PostgreSQL user; prefer SHAREPANEL_PG_USER"),
         QStringLiteral("user")},
        {QStringLiteral("pg-sslmode"),
         QStringLiteral("PostgreSQL SSL mode; prefer SHAREPANEL_PG_SSLMODE"),
         QStringLiteral("mode"), QStringLiteral("prefer")},
        {QStringLiteral("pg-pool-size"),
         QStringLiteral("PostgreSQL connection pool size; prefer SHAREPANEL_PG_POOL_SIZE"),
         QStringLiteral("count"), QStringLiteral("8")},
        {QStringLiteral("pg-connect-timeout-ms"),
         QStringLiteral("PostgreSQL connect timeout; prefer SHAREPANEL_PG_CONNECT_TIMEOUT_MS"),
         QStringLiteral("ms"), QStringLiteral("5000")},
        {QStringLiteral("center-host"),
         QStringLiteral("Upper server host for group server uplink"),
         QStringLiteral("host")},
        {QStringLiteral("center-port"),
         QStringLiteral("Upper server port for group server uplink"),
         QStringLiteral("port")},
        {QStringLiteral("center-account"),
         QStringLiteral("Management account on the upper server"),
         QStringLiteral("account")},
        {QStringLiteral("center-guid"),
         QStringLiteral("Guid of the management account on the upper server"),
         QStringLiteral("guid")},
        {QStringLiteral("center-password"),
         QStringLiteral("Password of the management account; "
                        "prefer SHAREPANEL_INTERMEDIATE_CENTER_PASSWORD"),
         QStringLiteral("password")},
        {QStringLiteral("client-host"),
         QStringLiteral("Ingress host reported to the upper server; "
                        "prefer SHAREPANEL_INTERMEDIATE_CLIENT_HOST"),
         QStringLiteral("host"), QStringLiteral("127.0.0.1")},
        {QStringLiteral("management-promotion"),
         QStringLiteral("Register as a management client and let the upper server "
                        "promote this connection via group_servers (default on)")},
        {QStringLiteral("status-timeout-ms"),
         QStringLiteral("Player status report expiry before primary-offline "
                        "notification (default 6000 ms)"),
         QStringLiteral("ms"), QStringLiteral("6000")},
        {QStringLiteral("max-replicas-per-room"),
         QStringLiteral("Maximum independent replica endpoints per room "
                        "(default 2, from config maxReplicasPerRoom)"),
         QStringLiteral("count")},
        {QStringLiteral("local-replica"),
         QStringLiteral("Start one local sharepanel-player replica per room")},
        {QStringLiteral("local-replica-account"),
         QStringLiteral("Upper-server account of the local replica"),
         QStringLiteral("account")},
        {QStringLiteral("local-replica-password"),
         QStringLiteral("Upper-server password of the local replica"),
         QStringLiteral("password")},
        {QStringLiteral("local-replica-guid"),
         QStringLiteral("GUID of the local replica"),
         QStringLiteral("guid")},
        {QStringLiteral("local-replica-name"),
         QStringLiteral("Display name of the local replica"),
         QStringLiteral("name")},
        {QStringLiteral("local-replica-preview"),
         QStringLiteral("Frame source of the local replica: screen, status-card, none"),
         QStringLiteral("mode"), QStringLiteral("status-card")},
        {QStringLiteral("local-replica-executable"),
         QStringLiteral("Path of sharepanel-player executable"),
         QStringLiteral("path")},
        {QStringLiteral("local-replica-restart-ms"),
         QStringLiteral("Restart delay after local replica exits"),
         QStringLiteral("ms"), QStringLiteral("2000")},
        {QStringLiteral("monitor-web-port"),
         QStringLiteral("Monitoring TV wall HTTP port (0 disables, default 19610)"),
         QStringLiteral("port"), QStringLiteral("19610")},
        {QStringLiteral("monitor-web-ws-port"),
         QStringLiteral("Monitoring TV wall WebSocket port (default http+1)"),
         QStringLiteral("port"), QStringLiteral("0")},
        {QStringLiteral("drain-self-test-ms"),
         QStringLiteral("Drain the server and stop after this many milliseconds "
                        "to verify graceful shutdown; expected exit code 75"),
         QStringLiteral("ms")},
    });
    sc::web::addDrogonUpgradeOptions(*parser);
}

void drainAndStop(QCoreApplication& app, spgs::control::RoomManagerRegistry& registry)
{
    registry.notifyOfflineAll(nullptr, kOfflineNoticeTimeoutMs);
    app.exit(kPlannedShutdownExitCode);
}

void installStopWatcher(QCoreApplication& app, spgs::control::RoomManagerRegistry& registry)
{
    auto* timer = new QTimer(&app);
    QObject::connect(timer, &QTimer::timeout, &app, [&app, &registry, timer]() {
        if (g_stopRequested == 0) {
            return;
        }
        g_stopRequested = 0;
        timer->stop();
        drainAndStop(app, registry);
    });
    timer->start(250);
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("SharePanel"));
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-player-group-server"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.2.0"));
    std::signal(SIGINT, stopSignalHandler);
    std::signal(SIGTERM, stopSignalHandler);
    sc::supervisor::SupervisorControl::attach(
        app, [](const QString&) { g_stopRequested = 1; });

    QCommandLineParser parser;
    configureParser(&parser);
    parser.process(app);

    QString configPath = optionValue(parser, "config", "SHAREPANEL_PLAYER_GS_CONFIG", {});
    if (configPath.isEmpty()) {
        const QString defaultPath = QCoreApplication::applicationDirPath() +
                                    QStringLiteral("/player-group-server.json");
        if (QFileInfo::exists(defaultPath)) {
            configPath = defaultPath;
        }
    }
    QJsonObject appConfig;
    if (!configPath.isEmpty()) {
        const auto loaded = spgs::config::loadJsonObject(configPath.toStdString());
        if (!loaded.ok()) {
            std::fprintf(stderr, "[player-gs] %s\n", loaded.error.c_str());
            return 2;
        }
        appConfig = loaded.object;
    }

    // Allow --group-id as the sole identity source (legacy CLI-only launch).
    if (parser.isSet(QStringLiteral("group-id")) &&
        appConfig.value(QStringLiteral("groupId")).isUndefined() &&
        appConfig.value(QStringLiteral("rooms")).isUndefined()) {
        bool ok = false;
        const auto parsed = parser.value(QStringLiteral("group-id")).toUInt(&ok);
        if (!ok || parsed == 0) {
            std::fprintf(stderr, "[player-gs] --group-id is not a valid positive integer\n");
            return 2;
        }
        appConfig.insert(QStringLiteral("groupId"), static_cast<qint64>(parsed));
    }

    const auto expanded = spgs::config::expandRooms(appConfig);
    if (!expanded.ok()) {
        std::fprintf(stderr, "[player-gs] %s\n", expanded.error.c_str());
        return 2;
    }

    // Embedded group server requires either config.groupId / config.rooms[] or
    // --group-id. Preserve the legacy behavior of running only the core
    // services when no group identity was supplied.
    const bool embedded = parser.isSet(QStringLiteral("group-id")) ||
                          !appConfig.value(QStringLiteral("groupId")).isUndefined() ||
                          !appConfig.value(QStringLiteral("rooms")).isUndefined();
    if (!embedded) {
        std::fprintf(stderr, "[player-gs] --group-id or config.groupId/rooms is required\n");
        return 2;
    }

    QString dataRoot = optionValue(parser, "data-root", "SHAREPANEL_PLAYER_GS_DATA_ROOT",
                                   appConfig, "dataRoot",
                                   QCoreApplication::applicationDirPath() +
                                       QStringLiteral("/data"));
    QString mediaBaseDir = optionValue(parser, "media-base-dir",
                                       "SHAREPANEL_PLAYER_GS_MEDIA_BASE_DIR",
                                       appConfig, "mediaBaseDir",
                                       QStringLiteral("media"));
    QString lightingDir = optionValue(parser, "lighting-dir",
                                      "SHAREPANEL_PLAYER_GS_LIGHTING_DIR",
                                      appConfig, "lightingDir",
                                      dataRoot + QStringLiteral("/lighting"));
    QDir().mkpath(lightingDir);
    QDir().mkpath(dataRoot);

    lighting::LightingAssetStore assetsStore(lightingDir.toStdString());
    lighting::LightingBindingStore bindingStore(
        (lightingDir + QStringLiteral("/bindings.json")).toStdString());
    std::string detail;
    if (!assetsStore.load(&detail)) {
        std::fprintf(stderr, "[player-gs] lighting assets load failed: %s\n", detail.c_str());
        return 1;
    }
    bindingStore.attachAssets(assetsStore);
    if (!bindingStore.load(&detail)) {
        std::fprintf(stderr, "[player-gs] lighting bindings load failed: %s\n", detail.c_str());
        return 1;
    }

    spgs::control::RoomManagerRegistry registry;
    spgs::control::RoomManager::StartOptions roomOptions;
    roomOptions.app = &app;
    roomOptions.dataRoot = dataRoot.toStdString();
    roomOptions.mediaBaseDir = mediaBaseDir.toStdString();
    roomOptions.lightingDir = lightingDir.toStdString();
    roomOptions.assets = &assetsStore;
    roomOptions.bindings = &bindingStore;
    const std::string startError = registry.startAll(
        expanded.rooms, roomOptions, &parser, expanded.maxRooms);
    if (!startError.empty()) {
        std::fprintf(stderr, "[player-gs] start failed: %s\n", startError.c_str());
        return 3;
    }
    installStopWatcher(app, registry);

    // The watchdog must outlive this scope so it stays active during app.exec().
    std::unique_ptr<sc::ProcessWatchdog> watchdog;
    sc::ProcessWatchdog::Options watchdogOptions;
    watchdogOptions.timeoutMs = static_cast<int>(optionUInt(
        parser, "watchdog-timeout-ms", "SHAREPANEL_WATCHDOG_TIMEOUT_MS",
        appConfig, "watchdogTimeoutMs", 30000));
    watchdogOptions.heartbeatMs = static_cast<int>(optionUInt(
        parser, "watchdog-heartbeat-ms", "SHAREPANEL_WATCHDOG_HEARTBEAT_MS",
        appConfig, "watchdogHeartbeatMs", 1000));
    watchdogOptions.dumpPath = optionValue(
        parser, "watchdog-dump", "SHAREPANEL_WATCHDOG_DUMP",
        appConfig, "watchdogDump", {});
    watchdogOptions.serverName = QStringLiteral("音视频管理服务器");
    watchdogOptions.object = QStringLiteral("av-management-server");
    watchdog.reset(new sc::ProcessWatchdog(watchdogOptions, &app));
    if (watchdogOptions.timeoutMs > 0) {
        watchdog->start();
        std::printf("[watchdog] enabled server=%s timeoutMs=%d heartbeatMs=%d\n",
                    "音视频管理服务器", watchdogOptions.timeoutMs,
                    watchdogOptions.heartbeatMs);
        std::fflush(stdout);
    } else {
        std::printf("[watchdog] disabled server=%s\n", "音视频管理服务器");
        std::fflush(stdout);
    }
    const int watchdogSelfTestMs = static_cast<int>(optionUInt(
        parser, "watchdog-self-test-ms", "SHAREPANEL_WATCHDOG_SELF_TEST_MS",
        appConfig, "watchdogSelfTestMs", 0));
    if (watchdogSelfTestMs > 0) {
        QTimer::singleShot(500, &app, [watchdogSelfTestMs]() {
            std::printf("[player-gs] watchdog self test: blocking event loop "
                        "for %d ms\n", watchdogSelfTestMs);
            std::fflush(stdout);
            std::this_thread::sleep_for(
                std::chrono::milliseconds(watchdogSelfTestMs));
        });
    }
    const int drainSelfTestMs = static_cast<int>(optionUInt(
        parser, "drain-self-test-ms", "SHAREPANEL_DRAIN_SELF_TEST_MS",
        appConfig, "drainSelfTestMs", 0));
    if (drainSelfTestMs > 0) {
        QTimer::singleShot(drainSelfTestMs, &app, [&]() {
            std::printf("[player-gs] drain self test: notifying offline and "
                        "draining\n");
            std::fflush(stdout);
            drainAndStop(app, registry);
        });
    }

    // Optional legacy SyncPlayer binary TCP plane, bound to the first room.
    std::unique_ptr<spgs::transport::PlayerTcpServer> legacyPlayerServer;
    if (parser.isSet(QStringLiteral("player-port"))) {
        bool ok = false;
        const quint16 playerPort = parser.value(QStringLiteral("player-port")).toUShort(&ok);
        if (!ok || playerPort == 0) {
            std::fprintf(stderr, "[player-gs] --player-port is not a valid port\n");
            return 2;
        }
        legacyPlayerServer.reset(
            new spgs::transport::PlayerTcpServer(registry.rooms().front()->sessions()));
        legacyPlayerServer->setAutoTickInterval(20);
        if (!legacyPlayerServer->listen(QHostAddress::Any, playerPort)) {
            std::fprintf(stderr, "[player-gs] listen on port %u failed\n",
                         static_cast<unsigned>(playerPort));
            return 1;
        }
    }

    std::unique_ptr<spgs::control::MonitorWeb> monitorWeb;
    const quint16 monitorPort = static_cast<quint16>(optionUInt(
        parser, "monitor-web-port", "SHAREPANEL_MONITOR_WEB_PORT",
        appConfig, "monitorWebPort", 19610));
    if (monitorPort != 0) {
        const quint16 monitorWsPort = static_cast<quint16>(optionUInt(
            parser, "monitor-web-ws-port", "SHAREPANEL_MONITOR_WS_PORT",
            appConfig, "monitorWebWsPort", 0));
        monitorWeb = std::make_unique<spgs::control::MonitorWeb>(
            registry, monitorPort, monitorWsPort);
        monitorWeb->setDrogonUpgrade(sc::web::drogonUpgradePort(parser),
                                     sc::web::drogonUpgradeHost(parser));
        QString monitorError;
        if (!monitorWeb->start(&monitorError)) {
            std::fprintf(stderr, "[player-gs] monitor web start failed: %s\n",
                         monitorError.toUtf8().constData());
            monitorWeb.reset();
        }
    }

    QStringList roomSummary;
    for (const auto& room : registry.rooms()) {
        roomSummary.append(QStringLiteral("%1(room=%2,client=%3,control=%4,uplink=%5)")
            .arg(room->groupId())
            .arg(room->roomId())
            .arg(room->clientPort())
            .arg(room->controlPort())
            .arg(room->uplinkEnabled() ? 1 : 0));
    }
    std::printf("READY legacy-player-port=%u rooms=%zu max-rooms=%u [%s] "
                "roomConfigs=%zu monitor-web=%u\n",
                legacyPlayerServer ? parser.value(QStringLiteral("player-port")).toUShort() : 0u,
                registry.size(),
                registry.maxRooms(),
                roomSummary.join(QStringLiteral(", ")).toUtf8().constData(),
                registry.rooms().front()->rooms().lightingConfigs().size(),
                monitorWeb ? static_cast<unsigned>(monitorWeb->port()) : 0u);
    std::fflush(stdout);
    const int exitCode = app.exec();
    if (monitorWeb) {
        monitorWeb->stop();
    }
    registry.closeAll();
    return exitCode;
}
