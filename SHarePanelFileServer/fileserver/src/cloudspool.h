#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QVector>

/**
 * 云端暂存（spool）REST 客户端，协议 fsrest/1。
 *
 * 语义：目标节点离线时，推送方把文件分片写进云端暂存区；目标节点上线后
 * 依据 ready.spool.objects 或周期巡检把对象拉回本地 store-dir。
 *
 * 实现要点：
 *   - 纯阻塞（QTcpSocket/QSslSocket::waitFor*），只允许在工作线程调用；
 *   - 每个请求独立建连，实例本身只读，可被多个线程共享；
 *   - 每个请求带 Authorization: FSSN sn=.., ts=.., mac=..，
 *     mac = HMAC-SHA256(token, "fsrest1:" + sn + ":" + METHOD + ":" + 不含查询串的路径 + ":" + ts)。
 */
class CloudSpool
{
public:
    struct Options {
        QString url;                 ///< fstls://host:9701 或 fs://host:9701
        QString token;               ///< 节点令牌
        QString sn;                  ///< 本节点 SN
        QString caFile;              ///< 追加 CA（PEM）
        QString pin;                 ///< 证书 SHA-256 指纹
        bool insecure = false;       ///< 跳过证书校验
        int timeoutMs = 30000;       ///< 单次 I/O 等待上限
        int retries = 2;             ///< 传输层失败后的重试次数
        qint64 blockSize = 0;        ///< 分片大小，0 表示按文件大小推导
    };

    struct ObjectInfo {
        QString objectId;
        QString path;
        QString sha256;
        QString blocks; ///< 位图字符串（'0'/'1' 每块一位）
        QString fromSn;
        qint64 size = 0;
        qint64 blockSize = 0;
    };

    explicit CloudSpool(const Options &options);

    bool valid() const { return m_valid; }
    QString url() const { return m_options.url; }

    /** 上传本地文件到暂存区（分片续传 + 原子 commit）；成功回填 objectId */
    bool uploadFile(const QString &localPath, const QString &targetSn, const QString &remotePath,
                    QString *objectId, QString *error);
    /** 列出投递给我（target == 本节点 SN）且已 commit 的对象 */
    bool listObjects(QVector<ObjectInfo> *objects, QString *error);
    /** 下载对象到 finalPath：分片取回、校验 SHA-256、原子替换 */
    bool downloadObject(const ObjectInfo &object, const QString &finalPath, QString *error);
    /** 删除对象（接收方消费后清理） */
    bool removeObject(const QString &objectId, QString *error);

private:
    struct RawReply {
        int status = 0;     ///< 0 表示传输层失败（见 error）
        QByteArray body;
        QString error;
    };

    RawReply call(const QString &method, const QString &target, const QByteArray &body,
                  const QString &contentType);
    RawReply withRetry(const QString &method, const QString &target, const QByteArray &body,
                       const QString &contentType);
    bool parseReply(const RawReply &reply, const QString &action, QJsonObject *object,
                    QString *error) const;
    QString authorization(const QString &method, const QString &path, qint64 tsMs) const;
    QString hostHeader() const;

    Options m_options;
    bool m_tls = true;
    QString m_host;
    quint16 m_port = 9701;
    bool m_valid = false;
};
