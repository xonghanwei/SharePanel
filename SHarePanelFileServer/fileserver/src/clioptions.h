#pragma once

#include <QString>
#include <QStringList>
#include <QVector>

#include "quotastate.h"
#include "ratelimiter.h"

struct CliOptions {
    // 监听与服务
    quint16 listenPort = 9600;
    quint16 httpPort = 9601; // 浏览器访问端口（0 表示关闭 HTTP）
    quint16 drogonWebPort = 0; // P4 Drogon 并行 HTTP 端口（0 表示关闭）
    QString drogonWebHost = QStringLiteral("0.0.0.0");
    quint16 discoveryPort = 9610; // 终端发现 UDP 端口（0 表示关闭发现）
    QString nodeName;             // 终端发现显示的节点名（空则取主机名）
    QStringList peers;            // 种子节点：host 或 host:discoveryPort（跨网段发现）
    bool listenEnabled = true;
    QString listenAddress = QStringLiteral("0.0.0.0");
    QString storeDir;
    bool allowAnyPath = false;
    bool verbose = false;
    bool logJson = false;  // 每行一个 JSON 对象（NDJSON）
    QString logFile;       // 非空表示日志追加写入该文件（抑制控制台与进度行）
    qint64 logMaxSize = 0; // 单个日志文件上限（字节），0 表示不轮转
    int logMaxFiles = 5;   // 轮转保留份数（含当前文件）
    QStringList logFields; // JSON 事件字段白名单，空表示不裁剪
    int timeoutSecs = 30;
    QString authKey; // 非空表示启用 HMAC-SHA256 握手鉴权（服务端与出站共用）
    int chunkSize = 65536;
    int maxThreads = 20;
    int maxInbound = 16;
    int maxOutbound = 4;
    int drainSecs = 10;
    qint64 limitRate = 0;     // 全局带宽上限（字节/秒），0 表示不限速
    qint64 limitRateTask = 0; // 单连接/单任务带宽上限（字节/秒），0 表示不限制
    QVector<DirRateRule> dirRates; // 目录级限速（--limit-rate-dir，P21）
    qint64 quota = 0;         // store-dir 全局容量上限（字节），0 表示不限制
    QVector<QuotaRule> quotaDirs; // 目录级配额（--quota-dir）
    int quotaRefreshSecs = 60;    // 配额周期校准间隔（秒），0 表示关闭
    bool ipcLock = true;          // 跨进程文件锁（QLockFile）
    int lockStaleSecs = 30;       // 跨进程锁过期判定秒数，0 表示不自动接管

    // 软件看门狗（--watchdog-* / SHAREPANEL_WATCHDOG_*）
    int watchdogTimeoutMs = 30000;
    int watchdogHeartbeatMs = 1000;
    QString watchdogDump;
    int watchdogSelfTestMs = 0;

    // 开机自启动 / 后台常驻（Windows 服务、Linux systemd）
    bool installAutostart = false;   // --install-autostart
    bool uninstallAutostart = false; // --uninstall-autostart
    bool autostartStatus = false;    // --autostart-status
    QString autostartMode;           // --autostart on|off|status（与上面三个开关等价）
    bool serviceRun = false;         // --service-run（由服务管理器拉起时内部使用）
    QString serviceName = QStringLiteral("FileServer"); // --service-name

    // 出站任务
    QString host;
    quint16 targetPort = 9600;
    int protoVersion = 3;
    int parallelBlocks = 1; // 块级多段并行段数（1~64，仅 v3）
    int retries = 3;
    bool resume = true;
    bool overwrite = false;
    bool failFast = false;
    QStringList sendSpecs;
    QStringList pullSpecs;
    QStringList sendDirSpecs;
    QStringList pullDirSpecs;
    QStringList excludePatterns; // 目录同步排除规则（glob，作用于相对路径）
    QStringList includePatterns; // 目录同步包含规则（非空时仅同步命中项）
    bool followLinks = false;    // 目录扫描/清单是否跟随符号链接（默认跳过）
    bool syncHash = false;       // 增量判定改用 SHA-256（pull-dir / send-dir --remote-check）
    bool remoteCheck = false;    // send-dir 推送前先比对远端清单，跳过已是最新的文件
    bool deleteExtras = false;   // 镜像删除多余文件（pull-dir 删本地；send-dir 需 --remote-check 删远端）
    bool dryRun = false;         // 预览镜像删除：只输出待删清单，不实际删除（需配合 --delete）
    int dirParallel = 1;         // 单个目录任务内并发传输的文件数（1~16，1=顺序）
    QString orderBy = QStringLiteral("name"); // 目录内文件顺序：name/size/mtime（P20）
    bool orderDesc = false;      // 目录内文件顺序降序（P20）
    QString op;
    QString sourcePath;
    QString remotePath;
    QString destPath;

    // FTP 客户端（P22）
    QString ftpHost;
    quint16 ftpPort = 21;
    QString ftpUser = QStringLiteral("anonymous");
    QString ftpPassword = QStringLiteral("anonymous");
    int ftpTimeoutSecs = 30;
    QStringList ftpUploadSpecs;
    QStringList ftpDownloadSpecs;

    // 云端中转（经云端服务器推送/拉取，P25）
    QString cloudUrl;         // --cloud-url：fstls://host:9700 或 fs://host:9700（明文）
    QString cloudSpoolUrl;    // --cloud-spool-url：暂存 REST 地址（默认取 cloud-url 端口 +1）
    QString cloudToken;       // --cloud-token：节点一次性令牌
    QString cloudTokenFile;   // --cloud-token-file：从文件读取令牌
    QString cloudMode;        // --cloud-mode：auto / relay / spool
    QString cloudCaFile;      // --cloud-ca：追加的 CA（PEM）
    QString cloudPin;         // --cloud-pin：证书 SHA-256 指纹（十六进制）
    bool cloudInsecure = false;    // --cloud-insecure：跳过证书校验（仅测试）
    int cloudRetry = 5;            // --cloud-retry：重连最大退避次数（0 表示无限重连）
    int cloudConnectTimeout = 10;  // --cloud-connect-timeout：建连/握手超时（秒）
    int cloudMaxChannels = 8;      // --cloud-max-channels：本节点并发通道上限
    int cloudSpoolDrain = 60;      // --cloud-spool-drain：暂存箱巡检间隔（秒，0 关闭）
    QString toSn;                  // --to-sn：云端中转的目标节点 SN（替代 --host/--port）
    QStringList cloudAllowSns;     // --cloud-allow-sn：允许向我发起通道的 SN（'*' 表示全部）

    // 云连接之 TCP 隧道专属配置（与 MQTT 完全独立）
    QString cloudTcpHost;          // --cloud-tcp-host（--cloud-url 的等价拆分写法）
    quint16 cloudTcpPort = 9700;   // --cloud-tcp-port
    bool cloudTcpTls = true;       // --cloud-tcp-tls / --cloud-tcp-plain
    int cloudHeartbeat = 15;       // --cloud-heartbeat：心跳间隔（秒）

    // 云连接之 MQTT 状态通道专属配置（与 TCP 完全独立）
    QString cloudMqttHost;         // --cloud-mqtt-host：非空即启用 MQTT 通道
    quint16 cloudMqttPort = 1883;  // --cloud-mqtt-port
    bool cloudMqttTls = false;     // --cloud-mqtt-tls
    QString cloudMqttCaFile;       // --cloud-mqtt-ca
    QString cloudMqttPin;          // --cloud-mqtt-pin
    bool cloudMqttInsecure = false; // --cloud-mqtt-insecure
    QString cloudMqttUser;          // --cloud-mqtt-user
    QString cloudMqttPassword;      // --cloud-mqtt-password
    QString cloudMqttPasswordFile;  // --cloud-mqtt-password-file
    QString cloudMqttClientId;      // --cloud-mqtt-client-id
    QString cloudMqttTopicPrefix = QStringLiteral("fsrelay/nodes"); // --cloud-mqtt-topic-prefix
    int cloudMqttQos = 1;                // --cloud-mqtt-qos（0/1）
    int cloudMqttKeepAlive = 30;         // --cloud-mqtt-keepalive/--cloud-mqtt-heartbeat（秒）
    int cloudMqttConnectTimeout = 10;    // --cloud-mqtt-connect-timeout（秒）
    int cloudMqttPublishTimeout = 5000;  // --cloud-mqtt-publish-timeout（毫秒）
    int cloudMqttReconnectMax = 30000;   // --cloud-mqtt-reconnect-max（毫秒）
    int cloudMqttStatusInterval = 30;    // --cloud-mqtt-status-interval（秒）
    bool cloudMqttCleanSession = true;   // --cloud-mqtt-no-clean-session 关闭
    int cloudMqttMaxPayload = 65536;     // --cloud-mqtt-max-payload（字节）
    int cloudMqttMinInterval = 200;      // --cloud-mqtt-min-interval（毫秒）
    int cloudMqttMaxQueue = 64;          // --cloud-mqtt-max-queue（条）
    int distMqttMaxFileBytes = 33554432; // --dist-mqtt-max-file：MQTT 分发单文件上限（默认 32 MiB，超限走云端暂存）

    /** 是否启用云端中转模式（TCP 隧道 / MQTT 通道任一给出地址即算） */
    bool hasCloud() const { return !cloudUrl.isEmpty() || !cloudTcpHost.isEmpty(); }

    /** 是否启用 MQTT 状态通道 */
    bool hasCloudMqtt() const { return !cloudMqttHost.isEmpty(); }

    // FTP 客户端增强（P23）
    QStringList ftpUploadDirSpecs;
    QStringList ftpDownloadDirSpecs;
    bool ftpUploadResume = false; // 允许从远端已有长度续传
    bool ftpDelete = false;       // 目录任务镜像删除
    bool ftpActive = false;       // 主动模式（PORT/EPRT，仅明文）
    int ftpTls = 0;               // 0=明文 1=显式 AUTH TLS 2=隐式 TLS
    bool ftpTlsInsecure = false;  // 跳过证书校验
    QString ftpCaFile;            // 追加 CA（PEM）

    bool hasOutboundTasks() const
    {
        return !sendSpecs.isEmpty() || !pullSpecs.isEmpty() || !sendDirSpecs.isEmpty()
               || !pullDirSpecs.isEmpty() || !op.isEmpty() || !ftpUploadSpecs.isEmpty()
               || !ftpDownloadSpecs.isEmpty() || !ftpUploadDirSpecs.isEmpty()
               || !ftpDownloadDirSpecs.isEmpty();
    }

    /** 自有协议的出站任务（--send/--pull/--send-dir/--pull-dir/--op） */
    bool hasProtocolTasks() const
    {
        return !sendSpecs.isEmpty() || !pullSpecs.isEmpty() || !sendDirSpecs.isEmpty()
               || !pullDirSpecs.isEmpty() || !op.isEmpty();
    }

    /** FTP 出站任务（--ftp-upload/--ftp-download/--ftp-upload-dir/--ftp-download-dir） */
    bool hasFtpTasks() const
    {
        return !ftpUploadSpecs.isEmpty() || !ftpDownloadSpecs.isEmpty()
               || !ftpUploadDirSpecs.isEmpty() || !ftpDownloadDirSpecs.isEmpty();
    }

    bool hasFtpDirTasks() const
    {
        return !ftpUploadDirSpecs.isEmpty() || !ftpDownloadDirSpecs.isEmpty();
    }
};

enum class CliStatus { Ok, Help, Version, Error };

struct CliResult {
    CliStatus status = CliStatus::Error;
    QString error;
    QString helpText;
    CliOptions options;
};

CliResult parseCliOptions(const QStringList &arguments);
