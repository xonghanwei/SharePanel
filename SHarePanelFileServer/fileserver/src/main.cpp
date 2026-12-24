#include <QAtomicInteger>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QJsonObject>
#include <QString>
#include <QSysInfo>
#include <QTcpSocket>
#include <QTimer>
#include <QVector>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <thread>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "SharePanel/Runtime/SoftwareWatchdog.h"
#include "SharePanel/Supervisor/SupervisorControl.h"
#include "autostart.h"
#include "clioptions.h"
#include "cloudlink.h"
#include "distmanager.h"
#include "cloudoptions.h"
#include "cloudprotocol.h"
#include "fileindex.h"
#include "filelockregistry.h"
#include "fileservice.h"
#include "httpserver.h"
#include "log.h"
#include "quotastate.h"
#include "ratelimiter.h"
#include "serverconfig.h"
#include "servercore.h"
#include "taskplanner.h"

namespace {

QAtomicInteger<int> g_stopRequested;

#ifdef Q_OS_WIN
BOOL WINAPI consoleHandler(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        g_stopRequested.storeRelease(1);
        return TRUE;
    }
    return FALSE;
}
#else
void posixHandler(int)
{
    g_stopRequested.storeRelease(1);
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

QString formatBytes(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024LL * 1024)
        return QStringLiteral("%1 KB").arg(QString::number(bytes / 1024.0, 'f', 1));
    if (bytes < 1024LL * 1024 * 1024)
        return QStringLiteral("%1 MB").arg(QString::number(bytes / 1048576.0, 'f', 1));
    return QStringLiteral("%1 GB").arg(QString::number(bytes / 1073741824.0, 'f', 1));
}

void printText(const QString &text, FILE *stream)
{
    QByteArray bytes = text.toUtf8();
    if (!bytes.endsWith('\n'))
        bytes.append('\n');
    fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), stream);
    fflush(stream);
}

/** 参数列表里是否已经有该选项（同时兼容 --x value 与 --x=value 两种写法） */
bool hasOption(const QStringList &arguments, const QString &name)
{
    for (const QString &arg : arguments) {
        if (arg == name || arg.startsWith(name + QLatin1Char('=')))
            return true;
    }
    return false;
}

/** 探测本机网页端口，验证「后台服务是否真的在跑」 */
bool probeLocalPort(quint16 port)
{
    if (port == 0)
        return false;
    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, port);
    const bool ok = socket.waitForConnected(500);
    socket.abort();
    return ok;
}

QString describeAutostartStatus(const Autostart::Status &status, const CliOptions &options)
{
    QStringList lines;
    lines << QStringLiteral("平台：%1（%2）")
                 .arg(QSysInfo::prettyProductName(), QSysInfo::currentCpuArchitecture());
    lines << QStringLiteral("自启动服务：%1").arg(status.serviceName);
    if (!status.supported) {
        lines << QStringLiteral("安装状态：当前平台不支持该命令");
        lines << status.detail;
        return lines.join(QLatin1Char('\n'));
    }

    lines << QStringLiteral("安装状态：%1")
                 .arg(status.installed ? QStringLiteral("已安装") : QStringLiteral("未安装"));
    if (status.installed) {
        lines << QStringLiteral("运行状态：%1")
                     .arg(status.running ? QStringLiteral("运行中") : QStringLiteral("未运行"));
        if (!status.detail.isEmpty())
            lines << QStringLiteral("详情：%1").arg(status.detail);
        if (!status.definition.isEmpty())
            lines << QStringLiteral("服务定义：%1").arg(status.definition);
    } else if (!status.detail.isEmpty()) {
        lines << status.detail;
    }

    const bool webReachable = probeLocalPort(options.httpPort);
    lines << QStringLiteral("网页端口 %1：%2")
                 .arg(options.httpPort)
                 .arg(webReachable ? QStringLiteral("可达（后台服务正在响应）")
                                   : QStringLiteral("不可达"));
    const bool protoReachable = options.listenEnabled && probeLocalPort(options.listenPort);
    if (options.listenEnabled) {
        lines << QStringLiteral("协议端口 %1：%2")
                     .arg(options.listenPort)
                     .arg(protoReachable ? QStringLiteral("可达") : QStringLiteral("不可达"));
    }
    return lines.join(QLatin1Char('\n'));
}

/**
 * 命令行云连接参数叠加到 node.json 已有配置之上（命令行优先），返回是否需要写回。
 * TCP 与 MQTT 两套参数分别独立处理：只给了 MQTT 地址就只覆盖 MQTT，反之亦然。
 */
bool applyCliCloudOverrides(const CliOptions &options, CloudSettings *settings)
{
    bool touched = false;

    // ---- TCP 隧道 ----
    if (!options.cloudTcpHost.isEmpty()) {
        settings->tcp.host = options.cloudTcpHost;
        settings->tcp.port = options.cloudTcpPort;
        settings->tcp.useTls = options.cloudTcpTls;
        settings->tcp.connectTimeoutSecs = options.cloudConnectTimeout;
        settings->tcp.heartbeatSecs = options.cloudHeartbeat;
        settings->tcp.retryLimit = options.cloudRetry;
        settings->tcp.maxChannels = options.cloudMaxChannels;
        settings->tcp.spoolDrainSecs = options.cloudSpoolDrain;
        settings->tcp.mode = options.cloudMode;
        settings->tcp.enabled = true;
        settings->enabled = true;
        touched = true;

        if (!options.cloudSpoolUrl.isEmpty()) {
            bool spoolTls = settings->tcp.spoolUseTls;
            QString spoolHost;
            quint16 spoolPort = 0;
            QString urlError;
            const quint16 fallback = static_cast<quint16>(settings->tcp.port + 1);
            if (CloudTransport::parseUrl(options.cloudSpoolUrl, fallback, &spoolTls, &spoolHost,
                                         &spoolPort, &urlError)) {
                settings->tcp.spoolHost = spoolHost;
                settings->tcp.spoolPort = spoolPort;
                settings->tcp.spoolUseTls = spoolTls;
            }
        }
    }
    if (!options.cloudToken.isEmpty()) {
        settings->tcp.token = options.cloudToken;
        touched = true;
    }
    if (!options.cloudCaFile.isEmpty()) {
        settings->tcp.caFile = options.cloudCaFile;
        touched = true;
    }
    if (!options.cloudPin.isEmpty()) {
        settings->tcp.pin = options.cloudPin;
        touched = true;
    }
    if (options.cloudInsecure) {
        settings->tcp.insecure = true;
        touched = true;
    }

    // ---- MQTT 状态通道 ----
    if (options.hasCloudMqtt()) {
        settings->mqtt.host = options.cloudMqttHost;
        settings->mqtt.port = options.cloudMqttPort;
        settings->mqtt.useTls = options.cloudMqttTls;
        settings->mqtt.caFile = options.cloudMqttCaFile;
        settings->mqtt.pin = options.cloudMqttPin;
        settings->mqtt.insecure = options.cloudMqttInsecure;
        settings->mqtt.username = options.cloudMqttUser;
        settings->mqtt.password = options.cloudMqttPassword;
        settings->mqtt.clientId = options.cloudMqttClientId;
        settings->mqtt.topicPrefix = options.cloudMqttTopicPrefix;
        settings->mqtt.qos = options.cloudMqttQos;
        settings->mqtt.keepAliveSecs = options.cloudMqttKeepAlive;
        settings->mqtt.connectTimeoutSecs = options.cloudMqttConnectTimeout;
        settings->mqtt.publishTimeoutMs = options.cloudMqttPublishTimeout;
        settings->mqtt.reconnectMaxMs = options.cloudMqttReconnectMax;
        settings->mqtt.statusIntervalSecs = options.cloudMqttStatusInterval;
        settings->mqtt.cleanSession = options.cloudMqttCleanSession;
        settings->mqtt.minPublishIntervalMs = options.cloudMqttMinInterval;
        settings->mqtt.maxPayloadBytes = options.cloudMqttMaxPayload;
        settings->mqtt.maxQueuedMessages = options.cloudMqttMaxQueue;
        settings->mqtt.enabled = true;
        settings->enabled = true;
        touched = true;
    }

    return touched;
}

} // namespace

static int runApplication(int argc, char *argv[]);

int main(int argc, char *argv[])
{
    if (Autostart::isServiceRunRequested(argc, argv)) {
        return Autostart::runAsService(argc, argv, &runApplication, []() {
            g_stopRequested.storeRelease(1);
        });
    }
    return runApplication(argc, argv);
}

static int runApplication(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("FileServer"));
    QCoreApplication::setApplicationVersion(QStringLiteral("2.0.0"));

    Log::setupConsole();

    const CliResult cli = parseCliOptions(app.arguments());
    if (cli.status == CliStatus::Help) {
        printText(cli.helpText, stdout);
        return 0;
    }
    if (cli.status == CliStatus::Version) {
        printText(QStringLiteral("FileServer %1").arg(QCoreApplication::applicationVersion()),
                  stdout);
        return 0;
    }
    if (cli.status == CliStatus::Error) {
        Log::error(Log::listenerScope(), cli.error);
        return 1;
    }

    const CliOptions &options = cli.options;

    // 自启动管理命令：只读/注册服务定义，不启动业务，处理完直接退出。
    if (options.installAutostart || options.uninstallAutostart || options.autostartStatus) {
        QString message;
        int code = 0;
        if (options.installAutostart) {
            QStringList serviceArgs =
                Autostart::sanitizeArguments(QCoreApplication::arguments().mid(1));
            // 服务没有控制台：固定绝对 store-dir 与滚动日志，避免落到 System32 与日志丢失。
            if (!hasOption(serviceArgs, QStringLiteral("--store-dir")))
                serviceArgs << QStringLiteral("--store-dir") << options.storeDir;
#ifdef Q_OS_WIN
            if (!hasOption(serviceArgs, QStringLiteral("--log-file"))) {
                serviceArgs << QStringLiteral("--log-file") << Autostart::defaultLogFile()
                            << QStringLiteral("--log-max-size") << QStringLiteral("10485760")
                            << QStringLiteral("--log-max-files") << QStringLiteral("5");
            }
#endif
            code = Autostart::install(options.serviceName, serviceArgs, true, &message);
        } else if (options.uninstallAutostart) {
            code = Autostart::uninstall(options.serviceName, &message);
        } else {
            message = describeAutostartStatus(Autostart::query(options.serviceName), options);
        }
        printText(message, code == 0 ? stdout : stderr);
        return code;
    }

    Log::setVerbose(options.verbose);
    Log::setJson(options.logJson);
    if (!options.logFields.isEmpty())
        Log::setFieldFilter(options.logFields);
    // 文件 sink 一旦启用，控制台与 \r 进度行都不再输出，避免两处重复。
    if (!options.logFile.isEmpty()) {
        QString logError;
        if (!Log::setLogFile(options.logFile, options.logMaxSize, options.logMaxFiles,
                             &logError)) {
            Log::error(Log::listenerScope(), logError);
            return 1;
        }
    }

    QString storeDir;
    QString storeError;
    if (!FileService::ensureStoreDir(options.storeDir, &storeDir, &storeError)) {
        Log::error(Log::listenerScope(), storeError);
        return 1;
    }

    // 启动即扫描 store-dir，把已有文件装入内存索引；拉取前先查索引去重。
    FileIndex index(storeDir);
    const int indexedFiles = index.scan();

    // 限速器与配额状态在进程生命周期内共享给全部入站会话与出站任务。
    RateLimiter limiter(options.limitRate);
    QuotaState quota(storeDir, options.quota, options.quotaDirs);

    // ---- 云服务器连接（TCP 隧道 + MQTT 状态通道，双协议并存且配置互相独立）----
    NodeConfig cloudNode;
    {
        QString nodeError;
        if (!cloudNode.load(storeDir, options.nodeName, &nodeError))
            Log::warn(Log::listenerScope(), QStringLiteral("节点配置加载失败：%1").arg(nodeError));
    }
    CloudSettings cloudSettings = CloudSettings::fromJson(cloudNode.cloudSettings());
    if (applyCliCloudOverrides(options, &cloudSettings)) {
        QString saveError;
        if (!cloudNode.setCloudSettings(cloudSettings.toJson(), &saveError))
            Log::warn(Log::listenerScope(),
                      QStringLiteral("云连接配置写回 node.json 失败：%1").arg(saveError));
    }

    bool hasPush = !options.sendSpecs.isEmpty() || !options.sendDirSpecs.isEmpty();
    bool hasPull = !options.pullSpecs.isEmpty() || !options.pullDirSpecs.isEmpty();
    if (options.op == QLatin1String("send"))
        hasPush = true;
    if (options.op == QLatin1String("pull"))
        hasPull = true;
    const QString cloudOp = hasPush && hasPull
                                ? QStringLiteral("mixed")
                                : (hasPull ? QStringLiteral("pull") : QStringLiteral("push"));

    CloudLink cloudLink;
    cloudLink.setIdentity(cloudNode.sn(),
                          options.nodeName.isEmpty() ? cloudNode.nodeName() : options.nodeName);
    cloudLink.setRuntime(storeDir, options.listenPort, options.chunkSize, cloudOp,
                         options.cloudAllowSns, options.toSn);

    // 无论是否启用都先装载配置：Web 端据此展示「已配置 / 未配置」，地址不回显。
    {
        QString cloudError;
        if (!cloudLink.start(cloudSettings, &cloudError)) {
            Log::error(Log::listenerScope(),
                       QStringLiteral("云服务器连接启动异常：%1").arg(cloudError));
            // 命令行显式启用时保持原有语义：直接失败退出；Web 配置的问题只告警
            if (options.hasCloud() || options.hasCloudMqtt())
                return 1;
        }
    }
    if (cloudSettings.anyProtocolEnabled()) {
        Log::info(Log::listenerScope(),
                  QStringLiteral("云服务器连接已启动：TCP %1 / MQTT %2（桥接端口 %3）")
                      .arg(cloudSettings.tcp.enabled ? QStringLiteral("开") : QStringLiteral("关"),
                           cloudSettings.mqtt.enabled ? QStringLiteral("开") : QStringLiteral("关"))
                      .arg(cloudLink.bridgePort()));
        if (cloudSettings.tcp.enabled) {
            if (options.toSn.isEmpty())
                Log::warn(Log::listenerScope(),
                          QStringLiteral("未指定 --to-sn：本节点只接收经云端转发的入站通道"));
            if (options.listenPort == 0)
                Log::warn(Log::listenerScope(),
                          QStringLiteral("--listen-port 0 与云端中转冲突：对端无法向你发起通道"));
            if (cloudLink.waitTcpReady(cloudSettings.tcp.connectTimeoutSecs * 1000 + 2000))
                Log::info(Log::listenerScope(), QStringLiteral("云端握手完成，可开始中转"));
            else
                Log::warn(Log::listenerScope(),
                          QStringLiteral("云端未在超时内就绪，出站任务会随重连一起重试"));
        }
    }

    // MQTT 文件分发（第 15 章）：挂在 CloudLink 的 MQTT 客户端上，双端同体
    DistManager::Options distOptions;
    distOptions.storeRoot = storeDir;
    distOptions.sn = cloudNode.sn();
    distOptions.mqttMaxFileBytes = options.distMqttMaxFileBytes;
    DistManager distManager(distOptions, &cloudLink);

    // 出站任务在启动监听前完成参数展开与校验，避免半启动状态。
    QVector<OutboundJob> jobs;
    if (options.hasOutboundTasks()) {
        QString jobError;
        if (!buildOutboundJobs(options, &jobs, &jobError)) {
            Log::error(Log::listenerScope(), jobError);
            return 1;
        }
    }

    ServerConfig config;
    config.storeDir = storeDir;
    config.listenAddress = options.listenAddress;
    config.listenPort = options.listenPort;
    config.httpPort = options.httpPort;
    config.discoveryPort = options.discoveryPort;
    config.discoveryEnabled = options.discoveryPort != 0;
    config.nodeName = options.nodeName;
    config.peers = options.peers;
    config.timeoutSecs = options.timeoutSecs;
    config.chunkSize = options.chunkSize;
    config.allowAnyPath = options.allowAnyPath;
    config.authKey = options.authKey;
    config.maxThreads = options.maxThreads;
    config.maxInbound = options.maxInbound;
    config.maxOutbound = options.maxOutbound;
    config.drainSecs = options.drainSecs;
    config.index = &index;
    config.limiter = &limiter;
    config.perTaskRate = static_cast<int>(options.limitRateTask);
    config.quota = &quota;
    config.followLinks = options.followLinks;
    config.cloud = &cloudLink;
    config.dist = &distManager;

    OutboundConfig outbound;
    outbound.host = options.host;
    outbound.port = options.targetPort;
    if (!options.toSn.isEmpty() && cloudLink.bridgePort() != 0) {
        if (!options.host.isEmpty()) {
            Log::warn(Log::listenerScope(),
                      QStringLiteral("--host 与 --to-sn 同时指定，已按 --to-sn 经云端中转（忽略 --host/%1）")
                          .arg(options.targetPort));
        }
        outbound.host = QStringLiteral("127.0.0.1");
        outbound.port = cloudLink.bridgePort();
    }
    outbound.ftpHost = options.ftpHost;
    outbound.ftpPort = options.ftpPort;
    outbound.ftpUser = options.ftpUser;
    outbound.ftpPassword = options.ftpPassword;
    outbound.ftpTimeoutSecs = options.ftpTimeoutSecs;
    outbound.ftpUploadResume = options.ftpUploadResume;
    outbound.ftpDelete = options.ftpDelete;
    outbound.ftpActive = options.ftpActive;
    outbound.ftpTls = options.ftpTls;
    outbound.ftpTlsInsecure = options.ftpTlsInsecure;
    outbound.ftpCaFile = options.ftpCaFile;
    outbound.timeoutSecs = options.timeoutSecs;
    outbound.chunkSize = options.chunkSize;
    outbound.protoVersion = options.protoVersion;
    outbound.parallelBlocks = options.parallelBlocks;
    outbound.authKey = options.authKey;
    outbound.retries = options.retries;
    outbound.resume = options.resume;
    outbound.overwrite = options.overwrite;
    outbound.failFast = options.failFast;
    outbound.includePatterns = options.includePatterns;
    outbound.excludePatterns = options.excludePatterns;
    outbound.followLinks = options.followLinks;
    outbound.syncHash = options.syncHash;
    outbound.remoteCheck = options.remoteCheck;
    outbound.deleteExtras = options.deleteExtras;
    outbound.dryRun = options.dryRun;
    outbound.dirParallel = options.dirParallel;
    if (options.orderBy == QLatin1String("size"))
        outbound.orderBy = OutboundOrder::Size;
    else if (options.orderBy == QLatin1String("mtime"))
        outbound.orderBy = OutboundOrder::Mtime;
    outbound.orderDesc = options.orderDesc;
    outbound.index = &index;
    outbound.limiter = &limiter;
    outbound.perTaskRate = static_cast<int>(options.limitRateTask);
    outbound.dirRates = options.dirRates;

    // 跨进程锁：锁文件集中放在 store-dir/.locks，按目标文件路径做摘要命名。
    FileLockRegistry locks(options.ipcLock ? storeDir + QStringLiteral("/.locks") : QString(),
                           options.lockStaleSecs);
    ServerCore core(config, &locks);

    TaskPlanner planner(outbound, config.maxOutbound, &locks, core.statsPtr());
    if (!jobs.isEmpty()) {
        QString planError;
        if (!planner.setJobs(jobs, &planError)) {
            Log::error(Log::listenerScope(), planError);
            return 1;
        }
    }

    if (options.listenEnabled) {
        QString startError;
        if (!core.start(&startError)) {
            Log::error(Log::listenerScope(), startError);
            return 1;
        }
    }

    // 浏览器入口与二进制协议监听相互独立；端口被占用时只告警，不影响协议服务。
    HttpServer http(config);
    if (options.httpPort != 0) {
        QString httpError;
        if (!http.start(&httpError))
            Log::warn(Log::listenerScope(), httpError);
        else
            Log::info(Log::listenerScope(),
                      QStringLiteral("网页版已启动：%1（局域网免鉴权，可浏览/上传/下载）")
                          .arg(http.listenDescription()));
    }
#if defined(SP_ENABLE_DROGON_WEB) && defined(__linux__)
    if (options.drogonWebPort != 0) {
        QString drogonError;
        if (http.startDrogonUpgrade(options.drogonWebPort, options.drogonWebHost, &drogonError))
            Log::info(Log::listenerScope(),
                      QStringLiteral("Drogon 并行网页版已启动：http://%1:%2/")
                          .arg(options.drogonWebHost).arg(options.drogonWebPort));
        else
            Log::warn(Log::listenerScope(),
                      QStringLiteral("Drogon 并行网页版启动失败：%1").arg(drogonError));
    }
#endif

    Log::info(Log::listenerScope(),
              QStringLiteral("FileServer %1 启动：监听 %2，store-dir=%3，线程 %4+%5/%6")
                  .arg(QCoreApplication::applicationVersion(),
                       options.listenEnabled ? core.listenDescription()
                                             : QStringLiteral("(已关闭)"),
                       storeDir)
                  .arg(config.maxInbound)
                  .arg(config.maxOutbound)
                  .arg(config.maxThreads));
    Log::info(Log::listenerScope(),
              QStringLiteral("文件索引：%1 已收录 %2 个文件").arg(storeDir).arg(indexedFiles));
    if (config.allowAnyPath)
        Log::warn(Log::listenerScope(),
                  QStringLiteral("--allow-any-path 已启用：跳过路径沙箱（仅限受控环境）"));
    if (locks.ipcEnabled()) {
        Log::info(Log::listenerScope(),
                  QStringLiteral("跨进程文件锁已启用：锁目录 %1，过期判定 %2 秒")
                      .arg(locks.lockDir())
                      .arg(locks.staleSecs() > 0 ? QString::number(locks.staleSecs())
                                                 : QStringLiteral("不自动接管")));
    } else if (!locks.errorText().isEmpty()) {
        Log::warn(Log::listenerScope(),
                  QStringLiteral("%1，已退化为仅进程内锁").arg(locks.errorText()));
    } else {
        Log::warn(Log::listenerScope(),
                  QStringLiteral("跨进程文件锁已禁用（--no-ipc-lock）：多实例共享 store-dir "
                                 "时无法互斥"));
    }
    if (!config.authKey.isEmpty())
        Log::info(Log::listenerScope(),
                  QStringLiteral("握手鉴权已启用：HMAC-SHA256（入站强制校验，出站自动应答）"));
    if (config.limiter && config.limiter->enabled())
        Log::info(Log::listenerScope(),
                  QStringLiteral("传输限速已启用：全局 %1/s（入站与出站共享）")
                      .arg(formatBytes(config.limiter->rate())));
    if (config.limiter && config.perTaskRate > 0)
        Log::info(Log::listenerScope(),
                  QStringLiteral("单连接限速已启用：每会话/任务 %1/s")
                      .arg(formatBytes(config.perTaskRate)));
    if (config.quota && config.quota->enabled()) {
        Log::info(Log::listenerScope(),
                  config.quota->globalLimit() > 0
                      ? QStringLiteral("配额已启用：全局上限 %1，当前占用 %2，目录规则 %3 条")
                            .arg(formatBytes(config.quota->globalLimit()),
                                 formatBytes(config.quota->usedTotal()))
                            .arg(config.quota->rules().size())
                      : QStringLiteral("目录配额已启用：当前占用 %1，规则 %2 条")
                            .arg(formatBytes(config.quota->usedTotal()))
                            .arg(config.quota->rules().size()));
        if (!config.quota->rules().isEmpty())
            Log::info(Log::listenerScope(),
                      QStringLiteral("配额规则：%1").arg(config.quota->describeRules()));
    }
    if (Log::logMaxSize() > 0)
        Log::info(Log::listenerScope(),
                  QStringLiteral("日志轮转已启用：单文件上限 %1，保留 %2 份")
                      .arg(formatBytes(Log::logMaxSize()))
                      .arg(Log::logMaxFiles()));
    if (!Log::fieldFilter().isEmpty())
        Log::info(Log::listenerScope(),
                  QStringLiteral("JSON 事件字段白名单：%1")
                      .arg(Log::fieldFilter().join(QLatin1Char(','))));

    if (!jobs.isEmpty()) {
        Log::info(Log::listenerScope(),
                  QStringLiteral("出站任务 %1 个：目标 %2:%3，并发 %4，协议 v%5，重试 %6")
                      .arg(jobs.size())
                      .arg(outbound.host.isEmpty() ? QStringLiteral("(FTP)")
                                                   : outbound.host)
                      .arg(outbound.host.isEmpty() ? outbound.ftpPort : outbound.port)
                      .arg(config.maxOutbound)
                      .arg(outbound.protoVersion)
                      .arg(outbound.retries));
        if (!outbound.ftpHost.isEmpty())
            Log::info(Log::listenerScope(),
                      QStringLiteral("FTP 目标已启用：%1:%2，用户 %3，超时 %4 秒")
                          .arg(outbound.ftpHost)
                          .arg(outbound.ftpPort)
                          .arg(outbound.ftpUser)
                          .arg(outbound.ftpTimeoutSecs));
        if (outbound.parallelBlocks > 1)
            Log::info(Log::listenerScope(),
                      QStringLiteral("块级多段并行已启用：每会话最多 %1 段")
                          .arg(outbound.parallelBlocks));
    }

    // 只要还有监听（协议或网页版）就常驻，任务跑完也不退出。
    if (!options.listenEnabled && options.httpPort == 0) {
        QObject::connect(&planner, &TaskPlanner::allFinished, &app, &QCoreApplication::quit,
                         Qt::QueuedConnection);
    }

    // 配额周期校准：按磁盘实际占用覆盖内存计数（覆盖外部进程写入/删除）。
    QTimer quotaTimer;
    if (config.quota && config.quota->enabled() && options.quotaRefreshSecs > 0) {
        QObject::connect(&quotaTimer, &QTimer::timeout, &app, [&quota]() {
            quota.recalibrate();
            Log::debug(Log::listenerScope(),
                       QStringLiteral("配额已校准：当前占用 %1").arg(formatBytes(quota.usedTotal())));
        });
        quotaTimer.start(options.quotaRefreshSecs * 1000);
    }

    installSignalHandlers();
    qputenv("SHAREPANEL_WATCHDOG_TIMEOUT_MS", QByteArray::number(options.watchdogTimeoutMs));
    qputenv("SHAREPANEL_WATCHDOG_HEARTBEAT_MS", QByteArray::number(options.watchdogHeartbeatMs));
    if (!options.watchdogDump.isEmpty()) {
        qputenv("SHAREPANEL_WATCHDOG_DUMP", options.watchdogDump.toUtf8());
    }
    auto watchdog = sc::startSoftwareWatchdogFromEnv(QStringLiteral("文件服务器"), &app);
    if (options.watchdogSelfTestMs > 0 && options.watchdogTimeoutMs > 0) {
        QTimer::singleShot(300, &app, [ms = options.watchdogSelfTestMs]() {
            std::printf("[watchdog] self test: blocking event loop for %d ms\n", ms);
            std::fflush(stdout);
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        });
    }
    sc::supervisor::SupervisorControl::attach(
        app, [](const QString&) { g_stopRequested.storeRelease(1); });

    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &app, [&app]() {
        if (g_stopRequested.loadAcquire() != 0)
            app.quit();
    });
    poll.start(200);

    QElapsedTimer uptime;
    uptime.start();

    planner.start();

    app.exec();

    core.stop();
    http.stop();
    planner.cancel(options.drainSecs * 1000);

    const TransferStats &stats = core.stats();
    const int taskCount = planner.taskCount();
    const int exitCode = planner.aggregateExitCode();
    const double elapsedSecs = uptime.elapsed() / 1000.0;

    const QString summaryText =
        QStringLiteral("[SUMMARY] tasks=%1 ok=%2 failed=%3 skipped=%4 bytes=%5 elapsed=%6s "
                       "exit=%7")
            .arg(taskCount)
            .arg(stats.ok.loadAcquire())
            .arg(stats.failed.loadAcquire())
            .arg(stats.skipped.loadAcquire())
            .arg(stats.bytes.loadAcquire())
            .arg(elapsedSecs, 0, 'f', 2)
            .arg(exitCode);

    QJsonObject summary;
    summary.insert(QStringLiteral("tasks"), taskCount);
    summary.insert(QStringLiteral("ok"), stats.ok.loadAcquire());
    summary.insert(QStringLiteral("failed"), stats.failed.loadAcquire());
    summary.insert(QStringLiteral("skipped"), stats.skipped.loadAcquire());
    summary.insert(QStringLiteral("bytes"), stats.bytes.loadAcquire());
    summary.insert(QStringLiteral("elapsed"), QString::number(elapsedSecs, 'f', 2).toDouble());
    summary.insert(QStringLiteral("exit"), exitCode);
    Log::event(Log::listenerScope(), QStringLiteral("summary"), summary, summaryText);

    cloudLink.stop();

    return exitCode;
}
