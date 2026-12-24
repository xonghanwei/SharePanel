#include "adminwebserver.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>

#include "SharePanel/Supervisor/SupervisorControl.h"

using namespace spadmin;


int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-admin-web"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("SharePanel super administrator web console"));
    parser.addHelpOption();
    const QCommandLineOption dbOption(
        QStringLiteral("db"), QStringLiteral("SQLite database path"), QStringLiteral("path"),
        envString("SHAREPANEL_ADMIN_DB", QStringLiteral("./admin-groups.sqlite3")));
    const QCommandLineOption dbDriverOption(
        QStringLiteral("db-driver"),
        QStringLiteral("Group database driver: sqlite or postgres"),
        QStringLiteral("driver"),
        envString("SHAREPANEL_ADMIN_DB_DRIVER",
                  envString("SHAREPANEL_DB_DRIVER", QStringLiteral("sqlite"))));
    const QCommandLineOption pgHostOption(
        QStringLiteral("pg-host"), QStringLiteral("PostgreSQL host"), QStringLiteral("host"),
        envString("SHAREPANEL_PG_HOST", QStringLiteral("127.0.0.1")));
    const QCommandLineOption pgPortOption(
        QStringLiteral("pg-port"), QStringLiteral("PostgreSQL port"), QStringLiteral("port"),
        QString::number(envPort("SHAREPANEL_PG_PORT", 5432)));
    const QCommandLineOption pgDbOption(
        QStringLiteral("pg-db"), QStringLiteral("PostgreSQL database name"), QStringLiteral("name"),
        envString("SHAREPANEL_PG_DATABASE", QStringLiteral("sharepanel")));
    const QCommandLineOption pgUserOption(
        QStringLiteral("pg-user"), QStringLiteral("PostgreSQL user"), QStringLiteral("user"),
        envString("SHAREPANEL_PG_USER", QStringLiteral("postgres")));
    const QCommandLineOption pgSslModeOption(
        QStringLiteral("pg-sslmode"), QStringLiteral("PostgreSQL sslmode"),
        QStringLiteral("mode"),
        envString("SHAREPANEL_PG_SSLMODE", QStringLiteral("prefer")));
    const QCommandLineOption pgPoolSizeOption(
        QStringLiteral("pg-pool-size"), QStringLiteral("PostgreSQL connection pool size"),
        QStringLiteral("count"),
        QString::number(envUInt("SHAREPANEL_PG_POOL_SIZE", 8)));
    const QCommandLineOption pgConnectTimeoutOption(
        QStringLiteral("pg-connect-timeout-ms"),
        QStringLiteral("PostgreSQL connection timeout in milliseconds"),
        QStringLiteral("ms"),
        QString::number(envUInt("SHAREPANEL_PG_CONNECT_TIMEOUT_MS", 5000)));
    const QCommandLineOption hostOption(
        QStringLiteral("host"), QStringLiteral("HTTP bind address"), QStringLiteral("host"),
        envString("SHAREPANEL_ADMIN_HOST", QStringLiteral("127.0.0.1")));
    const QCommandLineOption portOption(
        QStringLiteral("port"), QStringLiteral("HTTP port"), QStringLiteral("port"),
        QString::number(envPort("SHAREPANEL_ADMIN_HTTP_PORT", 19090)));
    const QCommandLineOption htmlOption(
        QStringLiteral("html"), QStringLiteral("Console HTML path"), QStringLiteral("path"),
        envString("SHAREPANEL_ADMIN_HTML",
                  QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("admin_console.html"))));
    const QString defaultSupervisorBin =
        QFileInfo::exists(QStringLiteral("/home/xong/SHarePanelSupervisor/build-linux/sharepanel-supervisor"))
            ? QStringLiteral("/home/xong/SHarePanelSupervisor/build-linux/sharepanel-supervisor")
            : QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("sharepanel-supervisor"));
    const QString defaultSupervisorConfig =
        QFileInfo::exists(QStringLiteral("/home/xong/SHarePanelSupervisor/config/sharepanel-supervisor.json"))
            ? QStringLiteral("/home/xong/SHarePanelSupervisor/config/sharepanel-supervisor.json")
            : QDir(QDir::homePath()).filePath(QStringLiteral("logs/supervisor/config.json"));
    const QCommandLineOption supervisorBinOption(
        QStringLiteral("supervisor-bin"), QStringLiteral("Supervisor executable path"),
        QStringLiteral("path"), envString("SHAREPANEL_SUPERVISOR_BIN", defaultSupervisorBin));
    const QCommandLineOption supervisorConfigOption(
        QStringLiteral("supervisor-config"), QStringLiteral("Supervisor config path"),
        QStringLiteral("path"), envString("SHAREPANEL_SUPERVISOR_CONFIG", defaultSupervisorConfig));
    const QCommandLineOption logDirOption(
        QStringLiteral("log-dir"), QStringLiteral("Supervisor log directory"),
        QStringLiteral("path"),
        envString("SHAREPANEL_SUPERVISOR_LOG_DIR",
                  QDir(QDir::homePath()).filePath(QStringLiteral("logs/supervisor"))));
    const QCommandLineOption linksOption(
        QStringLiteral("links"), QStringLiteral("Server links JSON override path"),
        QStringLiteral("path"), envString("SHAREPANEL_ACCESS_LINKS", QString()));
    const QCommandLineOption linkHostOption(
        QStringLiteral("link-host"), QStringLiteral("Host used in generated server links"),
        QStringLiteral("host"), envString("SHAREPANEL_ACCESS_LINK_HOST", QString()));
    parser.addOption(dbOption);
    parser.addOption(dbDriverOption);
    parser.addOption(pgHostOption);
    parser.addOption(pgPortOption);
    parser.addOption(pgDbOption);
    parser.addOption(pgUserOption);
    parser.addOption(pgSslModeOption);
    parser.addOption(pgPoolSizeOption);
    parser.addOption(pgConnectTimeoutOption);
    parser.addOption(hostOption);
    parser.addOption(portOption);
    parser.addOption(htmlOption);
    parser.addOption(supervisorBinOption);
    parser.addOption(supervisorConfigOption);
    parser.addOption(logDirOption);
    parser.addOption(linksOption);
    parser.addOption(linkHostOption);
    parser.process(app);

    const QString databasePath = parser.value(dbOption);
    const QString host = parser.value(hostOption);
    const QString htmlPath = parser.value(htmlOption);
    bool portOk = false;
    const quint16 port = static_cast<quint16>(parser.value(portOption).toUInt(&portOk));
    if (!portOk || port == 0) {
        std::cerr << "invalid HTTP port: " << parser.value(portOption).toStdString() << std::endl;
        return 1;
    }

    GroupServerOptions groupOptions;
    groupOptions.enabled = true;
    groupOptions.autoAssignGroupId = true;
    groupOptions.databasePath = databasePath.toStdString();
    groupOptions.databaseDriver =
        parser.value(dbDriverOption).trimmed().toLower().toStdString();
    PostgresStoreOptions& pg = groupOptions.postgres;
    pg.host = parser.value(pgHostOption).toStdString();
    bool pgPortOk = false;
    const uint pgPort = parser.value(pgPortOption).toUInt(&pgPortOk);
    if (pgPortOk && pgPort > 0 && pgPort <= 65535) {
        pg.port = static_cast<std::uint16_t>(pgPort);
    }
    pg.databaseName = parser.value(pgDbOption).toStdString();
    pg.user = parser.value(pgUserOption).toStdString();
    pg.password = envFirst({"SHAREPANEL_DB_PASSWORD",
                            "SHAREPANEL_PG_PASSWORD",
                            "PGPASSWORD"},
                           QString::fromStdString(pg.password))
                      .toStdString();
    pg.sslMode = parser.value(pgSslModeOption).toStdString();
    bool poolOk = false;
    const uint poolSize = parser.value(pgPoolSizeOption).toUInt(&poolOk);
    if (poolOk && poolSize > 0) {
        pg.poolSize = poolSize;
    }
    bool timeoutOk = false;
    const uint timeoutMs = parser.value(pgConnectTimeoutOption).toUInt(&timeoutOk);
    if (timeoutOk && timeoutMs > 0) {
        pg.connectTimeoutMs = timeoutMs;
    }

    GroupAdminHandle admin;
    sdk::Result result = SharePanelServerSdk::openGroupDatabase(groupOptions, &admin);
    if (!result.ok()) {
        std::cerr << "open group database failed: " << result.message << std::endl;
        return 2;
    }

    AdminWebServer::Options webOptions;
    webOptions.htmlPath = htmlPath;
    webOptions.supervisorBin = parser.value(supervisorBinOption);
    webOptions.supervisorConfig = parser.value(supervisorConfigOption);
    webOptions.logDir = parser.value(logDirOption);
    webOptions.databaseDriver = groupOptions.databaseDriver.c_str();
    webOptions.databasePath =
        (webOptions.databaseDriver == QLatin1String("postgres") ||
         webOptions.databaseDriver == QLatin1String("postgresql") ||
         webOptions.databaseDriver == QLatin1String("pgsql") ||
         webOptions.databaseDriver == QLatin1String("psql") ||
         webOptions.databaseDriver == QLatin1String("qpsql"))
            ? QStringLiteral("%1:%2/%3").arg(pg.host.c_str())
                  .arg(pg.port).arg(pg.databaseName.c_str())
            : databasePath;
    webOptions.webPort = port;

    AccessConsoleMonitor::Options monitorOptions;
    monitorOptions.logDir = webOptions.logDir;
    monitorOptions.linksPath = parser.value(linksOption);
    monitorOptions.supervisorBin = webOptions.supervisorBin;
    monitorOptions.supervisorConfig = webOptions.supervisorConfig;
    monitorOptions.linkHost = parser.value(linkHostOption);
    AccessConsoleMonitor monitor(admin, monitorOptions);
    monitor.start();
    webOptions.monitor = &monitor;

    AdminWebServer server(admin, webOptions);
    if (!server.listen(QHostAddress(host), port)) {
        std::cerr << "start admin web server failed" << std::endl;
        return 3;
    }

    const QString displayHost = (host.isEmpty() || host == QLatin1String("0.0.0.0") ||
                                 host == QLatin1String("::"))
                                    ? QStringLiteral("127.0.0.1")
                                    : host;
    std::cout << "SharePanel super admin web console" << std::endl;
    std::cout << "listening on " << host.toStdString() << ":" << port << std::endl;
    std::cout << "open http://" << displayHost.toStdString() << ":" << port << "/" << std::endl;
    std::cout << "database: driver=" << groupOptions.databaseDriver << " path="
              << databasePath.toStdString();
    if (groupOptions.databaseDriver == "postgres" ||
        groupOptions.databaseDriver == "postgresql" ||
        groupOptions.databaseDriver == "pgsql" ||
        groupOptions.databaseDriver == "psql" ||
        groupOptions.databaseDriver == "qpsql") {
        std::cout << " pg=" << pg.host << ":" << pg.port << "/" << pg.databaseName
                  << " user=" << pg.user;
    }
    std::cout << std::endl;

    sc::supervisor::SupervisorControl::attach(app);
    return app.exec();
}
