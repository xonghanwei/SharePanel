#pragma once

#include <QAtomicInteger>
#include <QString>
#include <QStringList>

/** 服务端运行配置（构造后只读，按值复制进每个会话） */
class FileIndex;
class RateLimiter;
class QuotaState;
class CloudLink;
class DistManager;

struct ServerConfig {
    QString storeDir;
    QString listenAddress = QStringLiteral("0.0.0.0");
    quint16 listenPort = 9600;
    quint16 httpPort = 9601; ///< 浏览器访问端口；0 表示不启动 HTTP
    int timeoutSecs = 30;
    int chunkSize = 65536;
    bool allowAnyPath = false;
    bool followLinks = false; // 目录清单是否跟随符号链接（默认跳过）
    QString authKey; // 非空表示启用 HMAC-SHA256 握手鉴权
    int maxThreads = 20;
    int maxInbound = 16;
    int maxOutbound = 4;
    int drainSecs = 10;
    FileIndex *index = nullptr;          // 进程内文件索引（可为空）
    RateLimiter *limiter = nullptr;      // 全局限速器（rate=0 时 acquire 为空操作）
    int perTaskRate = 0;                 // 单连接限速（字节/秒），0 表示不限制
    QuotaState *quota = nullptr;         // 全局 + 目录配额（可为空或未启用）
    QString nodeName;                    // 终端发现用节点名（空则取主机名）
    QStringList peers;                   // 种子节点：host 或 host:discoveryPort
    quint16 discoveryPort = 9610;        // UDP 发现端口
    bool discoveryEnabled = true;
    CloudLink *cloud = nullptr;          // 云服务器连接（TCP 隧道 + MQTT 通道，可为空）
    DistManager *dist = nullptr;         // MQTT 文件分发管理器（可为空）
};

/** 跨线程累计的入站统计 */
struct TransferStats {
    QAtomicInteger<qint64> ok;
    QAtomicInteger<qint64> failed;
    QAtomicInteger<qint64> skipped;
    QAtomicInteger<qint64> bytes;

    void reset()
    {
        ok.storeRelaxed(0);
        failed.storeRelaxed(0);
        skipped.storeRelaxed(0);
        bytes.storeRelaxed(0);
    }
};
