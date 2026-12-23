#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>

#include <functional>

class QFile;
class QSslSocket;
class QTcpServer;
class QTcpSocket;

/** FTP 客户端配置（P22/P23）：主动连接外部服务器，可选 FTPS 与主动模式 */
struct FtpConfig {
    enum class Tls { None, Explicit, Implicit };

    QString host;
    quint16 port = 21;
    QString user = QStringLiteral("anonymous");
    QString password = QStringLiteral("anonymous");
    int timeoutSecs = 30;
    Tls tls = Tls::None;
    bool tlsInsecure = false;
    QString tlsCaFile; // 追加信任的 CA（PEM）
    bool active = false; // 主动模式（PORT/EPRT），仅明文
};

/** 目录条目（MLSD/LIST 解析结果） */
struct FtpEntry {
    QString name;
    bool isDir = false;
    qint64 size = 0;
    qint64 mtimeMs = -1;
};

/**
 * 主动 FTP 客户端：一个实例完成「连接 → 登录 → TYPE I → 传输/查询/列目录 → QUIT」。
 * 控制连接与数据连接全程阻塞 I/O；所有等待按 250ms 切片轮询取消标志。
 * P23 起控制/数据连接均使用 QSslSocket（未启用 TLS 时为明文模式），
 * 并支持 MLSD/LIST、MKD/CWD、DELE/RMD 与 PORT/EPRT 主动模式。
 *
 * 错误码：network / timeout / unauthorized / not_found / ftp_error / tls_error / aborted；
 * 本地文件错误由调用方负责（local_error / no_space）。
 */
class FtpClient
{
public:
    using ThrottleFn = std::function<void(qint64)>;
    using ProgressFn = std::function<bool(qint64 done, qint64 total)>;
    using CancelFn = std::function<bool()>;

    FtpClient(const FtpConfig &config, ThrottleFn throttle = ThrottleFn(),
              ProgressFn progress = ProgressFn(), CancelFn cancelled = CancelFn());
    ~FtpClient();

    /** 连接控制端口并登录（必要时先升级 TLS，再 USER/PASS + TYPE I） */
    bool open(QString *code, QString *message);
    /** 尽力发送 QUIT 并关闭；可重复调用 */
    void close();

    /** SIZE：exists=false 表示远端不存在（550）；其它错误返回 false */
    bool remoteSize(const QString &path, qint64 *size, bool *exists, QString *code,
                    QString *message);
    /** MDTM：成功返回毫秒时间戳；服务器不支持时返回 false 且不填充 code（非致命） */
    bool remoteMtime(const QString &path, qint64 *mtimeMs, QString *message);

    /** MLSD（回退 LIST）列目录；name 为纯文件名，不含路径 */
    bool listDir(const QString &path, QVector<FtpEntry> *entries, QString *code, QString *message);
    /** MKD；created=false 表示远端已存在（550 视为已存在，由后续命令暴露真正错误） */
    bool makeDir(const QString &path, bool *created, QString *code, QString *message);
    /** 逐级创建目录（已存在视为成功） */
    bool ensureDir(const QString &path, QString *code, QString *message);
    /** DELE；removed=false 表示远端不存在 */
    bool removeFile(const QString &path, bool *removed, QString *code, QString *message);
    /** RMD；removed=false 表示不存在或非空 */
    bool removeDir(const QString &path, bool *removed, QString *code, QString *message);

    /**
     * 上传本地文件。resumeOffset > 0 时先 REST 再 STOR，从该偏移继续；
     * 服务器不支持 REST 时自动退回整文件重传。sentBytes 为实际发送的字节数。
     */
    bool upload(const QString &localPath, const QString &remotePath, qint64 resumeOffset,
                QString *code, QString *message, qint64 *sentBytes);

    /** 下载远端文件到已打开的 partFile（从 offset 开始写），totalSize 用于进度与长度校验 */
    bool download(const QString &remotePath, QFile *partFile, qint64 offset, qint64 totalSize,
                  QString *code, QString *message);

    /** 最近一次数据连接使用的模式："EPSV"/"PASV"/"PORT"/"EPRT"（日志/测试用） */
    const QString &lastPassiveMode() const { return m_passiveMode; }
    /** 最近一次 listDir 是否使用 MLSD（false 表示回退 LIST） */
    bool lastListingUsedMlsd() const { return m_listingMlsd; }

private:
    struct Reply {
        int code = 0;
        QString text;
    };

    bool connectControl(QString *code, QString *message);
    bool startTls(QSslSocket *socket, const QString &what, QString *code, QString *message);
    bool login(QString *code, QString *message);
    bool sendCommand(const QString &command, Reply *reply, QString *code, QString *message);
    bool readReply(Reply *reply, QString *code, QString *message);
    bool readLine(QString *line, QString *code, QString *message);
    bool waitConnected(QTcpSocket *socket, const QString &what, QString *code, QString *message);
    bool waitWritable(QTcpSocket *socket, QString *code, QString *message);

    /** 准备数据连接：被动模式先连接（TLS 立即握手），主动模式先监听并发送 PORT/EPRT */
    bool beginData(QString *code, QString *message);
    /** 主动模式在传输命令被接受后接受连接；被动模式直接返回已连好的数据 socket */
    bool finishData(QTcpSocket **data, QString *code, QString *message);
    void cleanupData();
    void configureSsl(QSslSocket *socket) const;

    /** 执行 MLSD/LIST 并取回完整清单文本；listingReply 为传输命令的应答码 */
    bool retrieveListing(const QString &command, const QString &path, QByteArray *text,
                         int *listingReply, QString *replyText, QString *code, QString *message);

    bool isCancelled() const;

    FtpConfig m_config;
    ThrottleFn m_throttle;
    ProgressFn m_progress;
    CancelFn m_cancelled;
    QSslSocket *m_control = nullptr;
    QTcpServer *m_listener = nullptr;
    QTcpSocket *m_data = nullptr;
    QByteArray m_rx;
    QString m_passiveMode;
    bool m_listingMlsd = false;
};
