#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QTimer>

#include <memory>

#include <atomic>
#include <csignal>
#include <cstdio>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "cloudconfig.h"
#include "log.h"
#include "metadb.h"
#include "mqttserver.h"
#include "relayserver.h"
#include "spoolapi.h"
#include "spoolstore.h"

namespace {

std::atomic<int> g_stopRequested{0};

#ifdef Q_OS_WIN
BOOL WINAPI consoleHandler(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        g_stopRequested.store(1);
        return TRUE;
    }
    return FALSE;
}
#else
void posixHandler(int)
{
    g_stopRequested.store(1);
}
#endif

void installSignalHandlers()
{
#ifdef Q_OS_WIN
    SetConsoleCtrlHandler(consoleHandler, TRUE);
#else
    std::signal(SIGINT, posixHandler);
    std::signal(SIGTERM, posixHandler);
#endif
}

void printText(const QString &text, FILE *stream)
{
    QByteArray bytes = text.toUtf8();
    if (!bytes.endsWith('\n'))
        bytes.append('\n');
    fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), stream);
    fflush(stream);
}

int runManagement(MetaDb *db, const CloudConfig &config)
{
    if (!config.addNode.isEmpty()) {
        QString token;
        QString tokenId;
        QString error;
        if (!db->addNode(config.addNode, config.nodeName, &token, &tokenId, &error)) {
            printText(QStringLiteral("登记失败：%1").arg(error), stderr);
            return 1;
        }
        printText(QStringLiteral("已登记节点 %1\n令牌（仅显示一次，请立即写入节点配置）：%2")
                      .arg(config.addNode, token),
                  stdout);
        return 0;
    }
    if (!config.rotateNode.isEmpty()) {
        QString token;
        QString tokenId;
        QString error;
        if (!db->rotateToken(config.rotateNode, &token, &tokenId, &error)) {
            printText(QStringLiteral("轮换失败：%1").arg(error), stderr);
            return 1;
        }
        printText(QStringLiteral("已轮换节点 %1 的令牌：%2").arg(config.rotateNode, token), stdout);
        return 0;
    }
    if (!config.removeNode.isEmpty()) {
        if (!db->removeNode(config.removeNode)) {
            printText(QStringLiteral("删除失败：节点不存在 %1").arg(config.removeNode), stderr);
            return 1;
        }
        printText(QStringLiteral("已删除节点 %1").arg(config.removeNode), stdout);
        return 0;
    }
    if (!config.targetNode.isEmpty() && (config.enableNode || config.disableNode)) {
        if (!db->setEnabled(config.targetNode, config.enableNode)) {
            printText(QStringLiteral("节点不存在：%1").arg(config.targetNode), stderr);
            return 1;
        }
        printText(QStringLiteral("节点 %1 已%2")
                      .arg(config.targetNode,
                           config.enableNode ? QStringLiteral("启用") : QStringLiteral("停用")),
                  stdout);
        return 0;
    }
    if (config.listNodes) {
        printText(QString::fromUtf8(
                      QJsonDocument(db->nodeList()).toJson(QJsonDocument::Indented)),
                  stdout);
        return 0;
    }
    if (!config.setAcl.isEmpty()) {
        for (const QString &rule : config.setAcl) {
            const QStringList fields = rule.split(QLatin1Char(':'));
            if (fields.size() < 2) {
                printText(QStringLiteral("ACL 规则格式错误：%1（应为 from:to[:op,op]）").arg(rule),
                          stderr);
                return 1;
            }
            const QString from = fields.at(0);
            const QString to = fields.at(1);
            QStringList ops;
            if (fields.size() >= 3)
                ops = fields.at(2).split(QLatin1Char(','), Qt::SkipEmptyParts);
            db->setAcl(from, to, ops);
            printText(QStringLiteral("已设置 ACL：%1 → %2（%3）")
                          .arg(from, to, ops.isEmpty() ? QStringLiteral("删除")
                                                       : ops.join(QLatin1Char(','))),
                      stdout);
        }
        return 0;
    }
    if (config.listAcl) {
        QJsonObject root;
        root.insert(QStringLiteral("allowAll"), db->allowAll());
        root.insert(QStringLiteral("rules"), db->aclList());
        printText(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)), stdout);
        return 0;
    }
    return -1; // 未命中任何管理命令
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("FileServerCloud"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));

    Log::setupConsole();

    const CloudConfig config = parseCloudOptions(app.arguments());
    if (config.help) {
        printText(cloudHelpText(), stdout);
        return 0;
    }
    if (config.version) {
        printText(QStringLiteral("FileServerCloud %1（fsrelay/1）")
                      .arg(QCoreApplication::applicationVersion()),
                  stdout);
        return 0;
    }
    if (!config.error.isEmpty()) {
        Log::error(Log::listenerScope(), config.error);
        return 1;
    }

    Log::setVerbose(config.verbose);
    Log::setJson(config.logJson);
    if (!config.logFile.isEmpty()) {
        QString error;
        if (!Log::setLogFile(config.logFile, config.logMaxSize, config.logMaxFiles, &error)) {
            Log::error(Log::listenerScope(), error);
            return 1;
        }
    }

    MetaDb db;
    QString error;
    if (!db.open(config.dataDir, &error)) {
        Log::error(Log::listenerScope(), error);
        return 1;
    }
    if (config.allowAll)
        db.setAllowAll(true);

    const int management = runManagement(&db, config);
    if (management >= 0)
        return management;

    SpoolStore store(config, &db);
    if (!store.open(&error)) {
        Log::error(Log::listenerScope(), error);
        return 1;
    }
    store.purgeExpired();

    RelayServer relay(config, &db, &store);
    if (!relay.start(&error)) {
        Log::error(Log::listenerScope(), error);
        return 1;
    }

    // --spool-port 0：纯实时中继形态，不监听暂存/指标端口（对端 ready.spool.enabled=false）。
    std::unique_ptr<SpoolApi> spoolApi;
    if (config.spoolPort != 0) {
        spoolApi.reset(new SpoolApi(config, &db, &store, &relay, false));
        if (!spoolApi->start(config.spoolPort, config.listenAddr, &error)) {
            Log::error(Log::listenerScope(), error);
            relay.stop();
            return 1;
        }
    } else {
        Log::info(Log::listenerScope(),
                  QStringLiteral("暂存/指标端口已关闭（--spool-port 0），仅提供实时中继"));
    }

    SpoolApi adminApi(config, &db, &store, &relay, true);
    if (config.adminPort != 0) {
        if (!adminApi.start(config.adminPort, QStringLiteral("127.0.0.1"), &error))
            Log::warn(Log::listenerScope(), error);
    } else {
        Log::info(Log::listenerScope(),
                  QStringLiteral("管理端口未开启（默认关闭；需要时用 --admin-port <端口> 临时打开）"));
    }

    // MQTT 状态通道接入：默认关闭以保持纯中继形态；开启后由服务端维护心跳与会话清理。
    std::unique_ptr<MqttServer> mqtt;
    if (config.mqttPort != 0) {
        MqttServer::Options mqttOptions;
        mqttOptions.port = config.mqttPort;
        mqttOptions.listenAddress = config.listenAddr;
        mqttOptions.heartbeatTimeoutSecs = config.mqttHeartbeatSecs;
        mqttOptions.sweepIntervalMs = config.mqttSweepMs;
        mqttOptions.maxPayloadBytes =
            static_cast<int>(qBound<qint64>(256, config.mqttMaxPayload, 16LL * 1024 * 1024));
        mqttOptions.maxClients = config.mqttMaxClients;
        mqttOptions.username = config.mqttUser;
        mqttOptions.password = config.mqttPassword;
        mqtt.reset(new MqttServer(mqttOptions));
        if (!mqtt->start(&error)) {
            Log::error(Log::listenerScope(), error);
            if (spoolApi)
                spoolApi->stop();
            adminApi.stop();
            relay.stop();
            return 1;
        }
    } else {
        Log::info(Log::listenerScope(),
                  QStringLiteral("MQTT 接入端口未开启（--mqtt-port 0），仅提供隧道中继"));
    }

    QTimer purgeTimer;
    purgeTimer.setInterval(60 * 1000);
    QObject::connect(&purgeTimer, &QTimer::timeout, [&store]() { store.purgeExpired(); });
    purgeTimer.start();

    // 运行状态埋点：每分钟输出一次 MQTT 会话与心跳统计，便于线上排查
    QTimer mqttStatsTimer;
    if (mqtt) {
        mqttStatsTimer.setInterval(60 * 1000);
        QObject::connect(&mqttStatsTimer, &QTimer::timeout, [&mqtt]() {
            if (mqtt)
                Log::info(Log::listenerScope(),
                          QStringLiteral("[CLOUD-MQTT] 运行统计 %1")
                              .arg(QString::fromUtf8(QJsonDocument(mqtt->statsJson())
                                                         .toJson(QJsonDocument::Compact))));
        });
        mqttStatsTimer.start();
    }

    QTimer stopTimer;
    stopTimer.setInterval(300);
    QObject::connect(&stopTimer, &QTimer::timeout, [&app]() {
        if (g_stopRequested.load() != 0)
            app.quit();
    });
    stopTimer.start();

    installSignalHandlers();

    QJsonObject state = relay.stateJson();
    Q_UNUSED(state)
    Log::info(Log::listenerScope(),
              QStringLiteral("FileServerCloud 已启动：数据目录 %1，隧道 %2:%3（%4），"
                             "暂存 %5:%6，管理 127.0.0.1:%7，MQTT %8:%9（心跳超时 %10 秒）")
                  .arg(QDir(config.dataDir).absolutePath())
                  .arg(config.listenAddr)
                  .arg(config.tunnelPort)
                  .arg(config.hasTls() ? QStringLiteral("TLS") : QStringLiteral("明文"))
                  .arg(config.listenAddr)
                  .arg(config.spoolPort)
                  .arg(config.adminPort)
                  .arg(config.mqttPort == 0 ? QStringLiteral("-") : config.listenAddr)
                  .arg(config.mqttPort)
                  .arg(config.mqttHeartbeatSecs));

    const int code = app.exec();

    if (mqtt)
        mqtt->stop();
    if (spoolApi)
        spoolApi->stop();
    adminApi.stop();
    relay.stop();
    Log::info(Log::listenerScope(), QStringLiteral("FileServerCloud 已退出"));
    return code;
}
