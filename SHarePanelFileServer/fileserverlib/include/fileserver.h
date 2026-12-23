#pragma once

#include <QObject>
#include <QPair>
#include <QString>
#include <QVector>

#include <functional>

#if defined(FILESERVERLIB_LIBRARY)
#  define FILESERVERLIB_EXPORT Q_DECL_EXPORT
#else
#  define FILESERVERLIB_EXPORT Q_DECL_IMPORT
#endif

/**
 * 文件服务器核心（协议 v3 + 网页版）的可嵌入版本。
 *
 * 用法：
 * @code
 *   FileServer server;
 *   FileServer::Options options;
 *   options.storeDir = "D:/share";
 *   options.listenPort = 9600;   // 0 = 不启用二进制协议
 *   options.httpPort = 9601;     // 0 = 不启用网页版
 *   QString error;
 *   if (!server.start(options, &error))
 *       qWarning() << error;
 * @endcode
 *
 * 约束：
 *   - 宿主必须运行 Qt 事件循环（QCoreApplication::exec 或等效循环），
 *     协议监听依赖它 accept；网页版另有独立线程，不受影响。
 *   - start() 与 stop() 应在同一线程调用；析构会自动 stop()。
 *   - 同一个进程可创建多个实例，但 storeDir 与端口不能冲突。
 *   - 库内部使用全局日志，多个实例共享同一日志接收器。
 */
class FILESERVERLIB_EXPORT FileServer : public QObject
{
    Q_OBJECT

public:
    /** 启动参数；未填字段使用括号中的默认值。 */
    struct Options
    {
        QString storeDir;                              ///< 必填：文件存储根目录
        QString listenAddress = QStringLiteral("0.0.0.0");
        int listenPort = 9600;                         ///< 0 表示不启用协议监听
        int httpPort = 9601;                           ///< 0 表示不启用网页版
        int timeoutSecs = 30;                          ///< 单次读写超时
        bool allowAnyPath = false;                     ///< 跳过路径沙箱（仅受控环境）
        bool followLinks = false;                      ///< 目录清单是否跟随符号链接
        QString authKey;                               ///< 非空启用 HMAC-SHA256 握手鉴权
        int maxThreads = 20;                           ///< 入站线程池大小
        int maxInbound = 16;                           ///< 最大并发入站会话
        int maxOutbound = 4;                           ///< 最大并发出站任务（pullDirectory 固定单任务）
        bool ipcLock = true;                           ///< 跨进程文件锁（.locks 目录）
        int lockStaleSecs = 30;                        ///< 跨进程锁过期判定
        qint64 globalQuotaBytes = 0;                   ///< 总配额，0 表示不限制
        QVector<QPair<QString, qint64>> dirQuotas;     ///< 目录配额：相对路径 → 上限字节
        qint64 globalRate = 0;                         ///< 全局限速（字节/秒），0 不限
        int perTaskRate = 0;                           ///< 单会话限速（字节/秒），0 不限
    };

    /** 运行统计（累计值）。 */
    struct Stats
    {
        qint64 ok = 0;
        qint64 failed = 0;
        qint64 skipped = 0;
        qint64 bytes = 0;
        int activeInbound = 0;
    };

    /** 目录拉取参数：把远端目录同步到本地（对应 CLI 的 --pull-dir）。 */
    struct PullOptions
    {
        QString localDir;                              ///< 必填：本地目标根目录
        QString host;                                  ///< 必填：远端主机
        int port = 9600;                               ///< 远端协议端口
        QString remoteDir = QStringLiteral(".");       ///< 远端目录（相对远端根）
        QString authKey;                               ///< 非空启用 HMAC-SHA256 握手鉴权
        int timeoutSecs = 30;                          ///< 单次读写超时
        int dirParallel = 8;                           ///< 目录内并发文件数（1~16）
        bool orderBySizeDesc = true;                   ///< 大文件先传
        int retries = 3;                               ///< 单文件重试次数
        /** 返回 true 表示要求中止；在拉取线程中周期轮询，可为空 */
        std::function<bool()> interrupted;
    };

    /** 目录拉取结果。 */
    struct PullResult
    {
        bool ok = false;
        bool cancelled = false;
        int pulled = 0;   ///< 新增/更新文件数
        int skipped = 0;  ///< 本地已是最新而跳过的文件数
        int failed = 0;   ///< 失败文件数
        QString message;  ///< 失败原因（ok=false 且非 cancelled 时）
    };

    /** 单文件拉取参数（对应 CLI 的 --op pull）。 */
    struct PullFileOptions
    {
        QString localFile;          ///< 必填：本地目标文件（含文件名）
        QString host;               ///< 必填：远端主机
        int port = 9600;            ///< 远端协议端口
        QString remotePath;         ///< 必填：远端文件路径（相对远端根）
        QString authKey;            ///< 非空启用 HMAC-SHA256 握手鉴权
        int timeoutSecs = 30;       ///< 单次读写超时
        int retries = 3;            ///< 失败重试次数
        /** 返回 true 表示要求中止；在拉取线程中周期轮询，可为空 */
        std::function<bool()> interrupted;
    };

    /** 单文件拉取结果。 */
    struct PullFileResult
    {
        bool ok = false;
        bool cancelled = false;
        QString message;  ///< 失败原因（ok=false 且非 cancelled 时）
    };

    enum LogLevel
    {
        Info = 0,
        Warn = 1,
        Error = 2,
        Debug = 3
    };

    /** 宿主日志接收器；在调用线程（实际是各会话线程）回调，需自行保证线程安全。 */
    using LogHandler = std::function<void(int level, const QString &scope, const QString &text)>;

    explicit FileServer(QObject *parent = nullptr);
    ~FileServer() override;

    /** 启动服务；失败返回 false 并写 error，已启动实例不受影响。 */
    bool start(const Options &options, QString *error = nullptr);
    void stop();
    bool isRunning() const;

    QString storeDir() const;
    /** 协议监听地址，如 "0.0.0.0:9600"；未启用时为空 */
    QString protocolAddress() const;
    /** 网页版地址（形如 http://主机:9601/）；未启用时为空 */
    QString webUrl() const;

    Stats stats() const;
    void resetStats();

    /**
     * 同步执行一次目录拉取（嵌入方的出站能力）。
     * 需在带 Qt 事件循环的线程调用；阻塞到本轮同步结束或 interrupted 返回 true。
     * 不依赖 FileServer 实例，可与 start() 的服务端能力并行使用。
     */
    static PullResult pullDirectory(const PullOptions &options);

    /**
     * 同步拉取单个文件（嵌入方的出站能力）。
     * 需在带 Qt 事件循环的线程调用；阻塞到文件传完或 interrupted 返回 true。
     * 本地已存在时直接覆盖；失败/中断时清理 .part 残留。
     */
    static PullFileResult pullFile(const PullFileOptions &options);

    /** 单文件推送参数（对应 CLI 的 --op send）。 */
    struct SendFileOptions
    {
        QString localFile;          ///< 必填：本地源文件
        QString host;               ///< 必填：远端主机
        int port = 9600;            ///< 远端协议端口
        QString remotePath;         ///< 远端目标路径（相对远端根）；为空时使用源文件名
        QString authKey;            ///< 非空启用 HMAC-SHA256 握手鉴权
        int timeoutSecs = 30;       ///< 单次读写超时
        int retries = 3;            ///< 失败重试次数
        /** 返回 true 表示要求中止；在推送线程中周期轮询，可为空 */
        std::function<bool()> interrupted;
    };

    /** 单文件推送结果。 */
    struct SendFileResult
    {
        bool ok = false;
        bool cancelled = false;
        QString message;  ///< 失败原因（ok=false 且非 cancelled 时）
    };

    /**
     * 同步推送单个文件到远端 FileServer（嵌入方的上传能力）。
     * 需在带 Qt 事件循环的线程调用；阻塞到文件传完或 interrupted 返回 true。
     * 远端已存在同名文件时覆盖。
     */
    static SendFileResult sendFile(const SendFileOptions &options);

    /** 接管库日志（传空恢复默认 stdout/stderr 输出）。全局生效。 */
    static void installLogHandler(LogHandler handler);
    /** 输出 Debug 级日志 */
    static void setVerbose(bool enabled);

signals:
    void started();
    void stopped();

private:
    Q_DISABLE_COPY(FileServer)

    class Private;
    Private *d = nullptr;
};
