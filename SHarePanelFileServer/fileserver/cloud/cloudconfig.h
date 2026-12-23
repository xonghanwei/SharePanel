#pragma once

#include <QString>
#include <QStringList>

/**
 * 云端中转服务（FileServerCloud）的运行参数。
 *
 * 端口分工（与《云端中转文件推送拉取服务-技术开发文档》第 2/13 章一致）：
 *   --tunnel-port 9700  节点隧道（TLS 长连接，多路复用）——中继唯一必需端口
 *   --spool-port  9701  暂存 REST + /metrics + /healthz（0 表示关闭，纯实时中继）
 *   --admin-port  0     管理接口（默认不监听，只监听 127.0.0.1；仅运维时临时开启）
 */
struct CloudConfig {
    QString dataDir = QStringLiteral("cloud-data");
    QString listenAddr = QStringLiteral("0.0.0.0");

    quint16 tunnelPort = 9700;
    quint16 spoolPort = 9701;
    quint16 adminPort = 0; // 0 表示不监听管理端口（纯中继默认不开放管理面）
    bool presence = false; // 是否向中转端点广播彼此上下线（默认关闭，云端不承担节点状态语义）

    QString certFile; // PEM 证书链；与 keyFile 同时给出才启用 TLS
    QString keyFile;  // PEM 私钥
    QString caFile;   // 可选：要求节点出示客户端证书时提供

    bool allowPlaintext = false; // 无证书时默认拒绝启动，需显式 --allow-plaintext 才允许明文
    bool allowAll = false;       // ACL 全通（等价于所有节点互相 "mixed"）

    qint64 maxSpoolBytes = 0;         // 全局暂存配额，0 = 不限
    qint64 maxSpoolBytesPerNode = 0;  // 单目标节点暂存配额，0 = 不限
    qint64 spoolTtlMs = 7LL * 24 * 3600 * 1000; // 暂存对象存活时间

    int heartbeatMs = 15000;      // 云端下发心跳间隔
    int deadTimeoutMs = 45000;    // 超过该时间没有任何帧即判定连接已死
    int maxChannelsPerNode = 16;  // 单连接并发通道上限
    int maxConnections = 512;     // 隧道连接总数上限

    /* ---- MQTT 状态通道接入（默认关闭，按需开启；云端仍只做转发） ---- */
    quint16 mqttPort = 0;           // --mqtt-port，0 表示不监听
    int mqttHeartbeatSecs = 30;     // --mqtt-heartbeat：心跳超时阈值（秒）
    int mqttSweepMs = 2000;         // --mqtt-sweep：心跳巡检间隔（毫秒）
    qint64 mqttMaxPayload = 65536;  // --mqtt-max-payload：单条消息负荷上限
    int mqttMaxClients = 256;       // --mqtt-max-clients：并发客户端上限
    QString mqttUser;               // --mqtt-user：非空则要求用户名
    QString mqttPassword;           // --mqtt-password：非空则要求密码

    bool verbose = false;
    bool logJson = false;
    QString logFile;
    qint64 logMaxSize = 0;
    int logMaxFiles = 3;

    bool help = false;
    bool version = false;

    /* ---- 离线管理命令（执行完即退出，不启动服务） ---- */
    QString addNode;    // --add-node SN
    QString nodeName;   // --name 显示名
    QString rotateNode; // --rotate-node SN
    QString removeNode; // --remove-node SN
    bool listNodes = false;
    bool enableNode = false;  // --enable / --disable 配合 --node
    bool disableNode = false;
    QString targetNode;
    QStringList setAcl; // --set-acl from:to:op[,op]
    bool listAcl = false;

    QString error;

    QString spoolDir() const { return dataDir + QStringLiteral("/spool"); }
    bool hasTls() const { return !certFile.isEmpty() && !keyFile.isEmpty(); }
};

CloudConfig parseCloudOptions(const QStringList &arguments);
QString cloudHelpText();
