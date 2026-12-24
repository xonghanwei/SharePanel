#include <QCommandLineParser>
#include <QCoreApplication>
#ifndef Q_OS_WIN
#include <QSocketNotifier>
#include <csignal>
#include <unistd.h>
#endif
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QStandardPaths>
#include <QTimer>

#include <iostream>
#include <string>

#include "SharePanel/Logging/LogForwarder.h"
#include "SharePanel/Logging/UnifiedLog.h"
#include "SharePanel/Runtime/SoftwareWatchdog.h"
#include "controlserver.h"
#include "supervisormanager.h"
#include "supervisorconfig.h"
#include "webconsole.h"

namespace {

using namespace spsup;

#ifndef Q_OS_WIN
int g_signalPipe[2] = {-1, -1};

// Let Qt handle SIGTERM/SIGINT on the event loop so aboutToQuit can stop all
// managed processes instead of leaving orphaned children in the cgroup.
void forwardTerminationSignal(int) {
    const char byte = 1;
    if (g_signalPipe[1] >= 0) {
        const ssize_t ignored = ::write(g_signalPipe[1], &byte, 1);
        Q_UNUSED(ignored);
    }
}
#endif

// The configuration is looked up in this order.
QString findConfiguration(const QString& explicitPath) {
    if (!explicitPath.isEmpty()) {
        return explicitPath;
    }
    QStringList candidates;
    const QString appData =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (!appData.isEmpty()) {
        candidates << QDir(appData).filePath(QStringLiteral("sharepanel-supervisor.json"));
    }
    candidates << QDir::current().filePath(QStringLiteral("sharepanel-supervisor.json"));
    candidates << QStringLiteral("/etc/sharepanel-supervisor.json");
    for (const QString& candidate : candidates) {
        if (QFileInfo::exists(candidate)) {
            return candidate;
        }
    }
    return {};
}

int sendCommand(const QString& socketName, const QString& command) {
    QLocalSocket socket;
    socket.connectToServer(socketName);
    if (!socket.waitForConnected(2000)) {
        std::cerr << "cannot connect to supervisor: "
                  << socket.errorString().toStdString() << "\n";
        return 1;
    }
    socket.write(command.toUtf8() + "\n");
    socket.flush();
    if (!socket.waitForReadyRead(2000)) {
        std::cerr << "supervisor did not answer\n";
        return 1;
    }
    const QByteArray reply = socket.readLine().trimmed();
    std::cout << reply.constData() << "\n";
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("SharePanel"));
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-supervisor"));
    QCoreApplication::setApplicationVersion(QStringLiteral("2.0.0"));

#ifndef Q_OS_WIN
    if (::pipe(g_signalPipe) == 0) {
        std::signal(SIGTERM, forwardTerminationSignal);
        std::signal(SIGINT, forwardTerminationSignal);
        auto* signalNotifier =
            new QSocketNotifier(g_signalPipe[0], QSocketNotifier::Read, &app);
        QObject::connect(signalNotifier, &QSocketNotifier::activated, &app,
                         [&app]() {
                             char buffer[16];
                             const ssize_t ignored =
                                 ::read(g_signalPipe[0], buffer, sizeof(buffer));
                             Q_UNUSED(ignored);
                             app.quit();
                         });
    }
#endif

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Generic process supervisor with liveness probes"));
    parser.addHelpOption();
    parser.addVersionOption();
    sc::addSoftwareWatchdogOptions(parser);
    parser.addPositionalArgument(
        QStringLiteral("command"),
        QStringLiteral("daemon (default), status, list, start, stop, shutdown, "
                       "kill, restart, ui-hide, ui-show, reload or quit; "
                       "the process commands accept a name"),
        QStringLiteral("[command] [name]"));
    parser.addOption({QStringLiteral("config"),
                      QStringLiteral("Configuration file"),
                      QStringLiteral("path")});
    parser.addOption({QStringLiteral("socket"),
                      QStringLiteral("Local control socket name"),
                      QStringLiteral("name")});
    parser.addOption({QStringLiteral("log"),
                      QStringLiteral("JSON Lines log directory"),
                      QStringLiteral("path")});
    parser.addOption({QStringLiteral("web-host"),
                      QStringLiteral("HTTP management console bind address"),
                      QStringLiteral("host")});
    parser.addOption({QStringLiteral("web-port"),
                      QStringLiteral("HTTP management console port (0 disables)"),
                      QStringLiteral("port")});
    parser.addOption({QStringLiteral("daemon-log"),
                      QStringLiteral("Path of the supervisor daemon stdout/stderr log to forward"),
                      QStringLiteral("path")});
    // The single process quick start keeps the previous command line usable.
    parser.addOption({QStringLiteral("target"),
                      QStringLiteral("Executable of the single managed process"),
                      QStringLiteral("path")});
    parser.addOption({QStringLiteral("target-args"),
                      QStringLiteral("Arguments of the single managed process"),
                      QStringLiteral("args")});
    parser.addOption({QStringLiteral("work-dir"),
                      QStringLiteral("Working directory of the managed process"),
                      QStringLiteral("dir")});
    parser.addOption({QStringLiteral("restart-delay-ms"),
                      QStringLiteral("Base restart delay in milliseconds"),
                      QStringLiteral("ms"), QStringLiteral("1000")});
    parser.addOption({QStringLiteral("max-restarts"),
                      QStringLiteral("Maximum automatic restarts in the window"),
                      QStringLiteral("count"), QStringLiteral("5")});
    parser.addOption({QStringLiteral("window-ms"),
                      QStringLiteral("Restart counting window in milliseconds"),
                      QStringLiteral("ms"), QStringLiteral("60000")});
    parser.process(app);

    const QStringList positional = parser.positionalArguments();
    const QString command =
        positional.isEmpty() ? QStringLiteral("daemon") : positional.first();
    const QString commandArgument = positional.size() > 1 ? positional.at(1) : QString();

    // The socket name comes from the configuration, the command line may
    // override it.
    QString configurationPath = findConfiguration(parser.value(QStringLiteral("config")));
    QString error;
    SupervisorConfig configuration;
    bool haveConfiguration = false;
    if (!configurationPath.isEmpty()) {
        configuration = SupervisorConfig::fromFile(configurationPath, &error);
        if (!error.isEmpty()) {
            std::cerr << error.toStdString() << "\n";
            return 4;
        }
        haveConfiguration = true;
    }

    if (parser.isSet(QStringLiteral("socket"))) {
        configuration.socketName = parser.value(QStringLiteral("socket"));
    }
    if (parser.isSet(QStringLiteral("log"))) {
        configuration.logPath = parser.value(QStringLiteral("log"));
    }
    if (parser.isSet(QStringLiteral("web-host"))) {
        configuration.web.host = parser.value(QStringLiteral("web-host"));
    }
    if (parser.isSet(QStringLiteral("web-port"))) {
        configuration.web.port =
            static_cast<quint16>(parser.value(QStringLiteral("web-port")).toUInt());
    }
    if (!haveConfiguration && parser.isSet(QStringLiteral("target"))) {
        // The quick start mode: one process, configured on the command line.
        RestartPolicy policy;
        policy.delayMs = parser.value(QStringLiteral("restart-delay-ms")).toInt();
        policy.maxRestarts = parser.value(QStringLiteral("max-restarts")).toInt();
        policy.windowMs = parser.value(QStringLiteral("window-ms")).toInt();
        configuration = SupervisorConfig::singleProcess(
            QStringLiteral("process"),
            parser.value(QStringLiteral("target")),
            QProcess::splitCommand(parser.value(QStringLiteral("target-args"))),
            parser.value(QStringLiteral("work-dir")),
            policy);
        configuration.logPath = QStringLiteral("supervisor.log");
    }

    if (command != QLatin1String("daemon")) {
        // A control command only needs the socket name; the configuration is
        // only needed to learn it.
        if (!haveConfiguration && !parser.isSet(QStringLiteral("socket")) &&
            !parser.isSet(QStringLiteral("target"))) {
            std::cerr << "no configuration found; use --config or --socket\n";
            return 4;
        }
        const QString socketName =
            parser.isSet(QStringLiteral("socket"))
                ? parser.value(QStringLiteral("socket"))
                : configuration.socketName;
        if (commandArgument.isEmpty()) {
            return sendCommand(socketName, command);
        }
        return sendCommand(socketName, command + QStringLiteral(" ") + commandArgument);
    }

    if (configuration.processes.isEmpty()) {
        std::cerr << "no managed process in the configuration\n";
        return 4;
    }

    SupervisorManager manager(configuration, &app);
    const auto reloadConfig = [&]() {
        if (configurationPath.isEmpty()) {
            return false;
        }
        QString reloadError;
        const SupervisorConfig reloaded =
            SupervisorConfig::fromFile(configurationPath, &reloadError);
        if (!reloadError.isEmpty()) {
            std::cerr << reloadError.toStdString() << "\n";
            return false;
        }
        return manager.reload(reloaded, &reloadError);
    };
    ControlServer control(&manager, configuration.socketName, reloadConfig);

    QString listenError;
    if (!control.listen(&listenError)) {
        std::cerr << "cannot listen control socket: "
                  << listenError.toStdString() << "\n";
        return 3;
    }

    WebConsoleServer webConsole(&manager, reloadConfig, &app);
    if (configuration.web.enabled && configuration.web.port != 0) {
        QString webError;
        if (!webConsole.listen(configuration.web.host, configuration.web.port, &webError)) {
            std::cerr << "cannot listen web console: " << webError.toStdString() << "\n";
            return 3;
        }
        const QString displayWebHost =
            (configuration.web.host.isEmpty() || configuration.web.host == QLatin1String("0.0.0.0") ||
             configuration.web.host == QLatin1String("::"))
                ? QStringLiteral("127.0.0.1")
                : configuration.web.host;
        std::cout << "web console listening on " << configuration.web.host.toStdString()
                  << ":" << webConsole.listenPort() << std::endl;
        std::cout << "open http://" << displayWebHost.toStdString() << ":"
                  << webConsole.listenPort() << "/" << std::endl;
    }

    // The child processes get a graceful stop when the supervisor goes away.
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [&]() {
        manager.stopAll();
        QThread::msleep(200);
    });

    // 守护进程自身（systemd stdout/stderr）的日志也统一提交日志服务器。
    // 优先使用显式参数/环境变量；否则依次探测常见位置。
    QStringList daemonLogCandidates;
    if (parser.isSet(QStringLiteral("daemon-log"))) {
        daemonLogCandidates << parser.value(QStringLiteral("daemon-log"));
    }
    if (qEnvironmentVariableIsSet("SHAREPANEL_SUPERVISOR_DAEMON_LOG")) {
        daemonLogCandidates << qEnvironmentVariable("SHAREPANEL_SUPERVISOR_DAEMON_LOG");
    }
    daemonLogCandidates << QDir(QFileInfo(configuration.logPath).absolutePath())
                               .filePath(QStringLiteral("supervisor-daemon.log"))
                        << QDir(QDir::homePath()).filePath(
                               QStringLiteral("logs/supervisor-daemon.log"));
    QString daemonLogPath = daemonLogCandidates.last();
    for (const QString& candidate : daemonLogCandidates) {
        if (QFileInfo::exists(candidate)) {
            daemonLogPath = candidate;
            break;
        }
    }
    std::cout << "forwarding daemon log: " << daemonLogPath.toStdString() << std::endl;
    qint64 daemonLogOffset = 0;
    {
        QFile initial(daemonLogPath);
        if (initial.open(QIODevice::ReadOnly)) {
            daemonLogOffset = initial.size();
        }
    }
    auto* daemonLogTimer = new QTimer(&app);
    QObject::connect(daemonLogTimer, &QTimer::timeout, &app, [daemonLogPath, &daemonLogOffset]() {
        QFile file(daemonLogPath);
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return;
        if (file.size() < daemonLogOffset) daemonLogOffset = 0;
        if (!file.seek(daemonLogOffset)) return;
        const QByteArray data = file.readAll();
        daemonLogOffset = file.pos();
        file.close();
        for (const QByteArray& raw : data.split('\n')) {
            const QByteArray line = raw.trimmed();
            if (line.isEmpty()) continue;
            sc::logging::LogForwarder::enqueue(
                sc::logging::normalizeLogLine(QString::fromUtf8(line),
                                              QStringLiteral("守护进程"),
                                              QStringLiteral("supervisor-daemon")));
        }
    });
    daemonLogTimer->start(1000);

    manager.start();
    auto watchdog = sc::startSoftwareWatchdog(parser, QStringLiteral("守护进程"), &app);
    return app.exec();
}
