#include "fileserver.h"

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

#include <QDebug>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QTimer>

namespace {

// 启动任务并阻塞到全部完成 / 调用方中断；返回是否成功（未取消且退出码为 0）
bool runPlanner(TaskPlanner &planner, const std::function<bool()> &interrupted, bool *cancelled)
{
    QEventLoop loop;
    QObject::connect(&planner, &TaskPlanner::allFinished, &loop, &QEventLoop::quit);
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&]() {
        if (interrupted && interrupted()) {
            *cancelled = true;
            loop.quit();
        }
    });
    poll.start(200);
    planner.start();
    loop.exec();
    poll.stop();

    if (*cancelled)
        planner.cancel(1000);
    return !*cancelled && planner.aggregateExitCode() == 0;
}

} // namespace

/** 把内部的 ServerConfig 与生命周期对象收在一起，头文件不暴露任何内部类型。 */
class FileServer::Private
{
public:
    FileServer::Options options;
    QString storeDir;

    FileLockRegistry *locks = nullptr;
    FileIndex *index = nullptr;
    RateLimiter *limiter = nullptr;
    QuotaState *quota = nullptr;
    ServerCore *core = nullptr;
    HttpServer *http = nullptr;

    bool running = false;

    void release()
    {
        if (http) {
            http->stop();
            delete http;
            http = nullptr;
        }
        if (core) {
            core->stop();
            delete core;
            core = nullptr;
        }
        delete quota;
        quota = nullptr;
        delete index;
        index = nullptr;
        delete limiter;
        limiter = nullptr;
        delete locks;
        locks = nullptr;
        running = false;
    }
};

FileServer::FileServer(QObject *parent)
    : QObject(parent), d(new Private)
{
}

FileServer::~FileServer()
{
    stop();
    delete d;
}

bool FileServer::start(const Options &options, QString *error)
{
    const auto fail = [error](const QString &text) {
        if (error)
            *error = text;
        return false;
    };

    if (d->running)
        return fail(QStringLiteral("服务已在运行，先调用 stop()"));

    if (options.listenPort == 0 && options.httpPort == 0)
        return fail(QStringLiteral("listenPort 与 httpPort 均为 0，没有任何可提供的服务"));

    QString resolved;
    QString storeError;
    if (!FileService::ensureStoreDir(options.storeDir, &resolved, &storeError))
        return fail(storeError);

    d->options = options;
    d->storeDir = resolved;

    d->index = new FileIndex(resolved);
    d->index->scan();
    d->limiter = new RateLimiter(options.globalRate);

    QVector<QuotaRule> rules;
    rules.reserve(options.dirQuotas.size());
    for (const auto &pair : options.dirQuotas) {
        QuotaRule rule;
        rule.relDir = normalizeRelPath(pair.first);
        rule.bytes = pair.second;
        rules.append(rule);
    }
    d->quota = new QuotaState(resolved, options.globalQuotaBytes, rules);

    d->locks = new FileLockRegistry(
        options.ipcLock ? resolved + QStringLiteral("/.locks") : QString(),
        options.lockStaleSecs);

    ServerConfig config;
    config.storeDir = resolved;
    config.listenAddress = options.listenAddress;
    config.listenPort = static_cast<quint16>(options.listenPort);
    config.httpPort = static_cast<quint16>(options.httpPort);
    config.timeoutSecs = options.timeoutSecs;
    config.allowAnyPath = options.allowAnyPath;
    config.followLinks = options.followLinks;
    config.authKey = options.authKey;
    config.maxThreads = options.maxThreads;
    config.maxInbound = options.maxInbound;
    config.maxOutbound = options.maxOutbound;
    config.index = d->index;
    config.limiter = d->limiter;
    config.perTaskRate = options.perTaskRate;
    config.quota = d->quota;

    if (d->locks->errorText().isEmpty() == false) {
        Log::warn(Log::listenerScope(),
                  QStringLiteral("%1，已退化为仅进程内锁").arg(d->locks->errorText()));
    }

    if (options.listenPort != 0) {
        d->core = new ServerCore(config, d->locks);
        QString coreError;
        if (!d->core->start(&coreError)) {
            d->release();
            return fail(coreError);
        }
        Log::info(Log::listenerScope(),
                  QStringLiteral("协议监听已启动：%1（store-dir=%2）")
                      .arg(d->core->listenDescription(), resolved));
    }

    if (options.httpPort != 0) {
        d->http = new HttpServer(config);
        QString httpError;
        if (d->http->start(&httpError)) {
            Log::info(Log::listenerScope(),
                      QStringLiteral("网页版已启动：%1").arg(d->http->listenDescription()));
        } else {
            // 与 CLI 行为一致：还有协议监听时网页版失败只告警。
            delete d->http;
            d->http = nullptr;
            if (!d->core) {
                d->release();
                return fail(httpError);
            }
            Log::warn(Log::listenerScope(), httpError);
        }
    }

    d->running = true;
    emit started();
    return true;
}

void FileServer::stop()
{
    if (!d->running && !d->core && !d->http)
        return;
    d->release();
    emit stopped();
}

bool FileServer::isRunning() const
{
    return d->running;
}

QString FileServer::storeDir() const
{
    return d->storeDir;
}

QString FileServer::protocolAddress() const
{
    return d->core ? d->core->listenDescription() : QString();
}

QString FileServer::webUrl() const
{
    return d->http ? d->http->listenDescription() : QString();
}

FileServer::Stats FileServer::stats() const
{
    Stats result;
    if (!d->core)
        return result;
    const TransferStats &raw = d->core->stats();
    result.ok = raw.ok.loadRelaxed();
    result.failed = raw.failed.loadRelaxed();
    result.skipped = raw.skipped.loadRelaxed();
    result.bytes = raw.bytes.loadRelaxed();
    result.activeInbound = d->core->activeInbound();
    return result;
}

void FileServer::resetStats()
{
    if (d->core)
        d->core->statsPtr()->reset();
}

void FileServer::installLogHandler(LogHandler handler)
{
    if (!handler) {
        Log::setSink(Log::Sink());
        return;
    }
    Log::setSink([handler](Log::Level level, const QString &scope, const QString &text) {
        handler(static_cast<int>(level), scope, text);
    });
}

void FileServer::setVerbose(bool enabled)
{
    Log::setVerbose(enabled);
}

FileServer::PullResult FileServer::pullDirectory(const PullOptions &options)
{
    PullResult result;
    if (options.localDir.trimmed().isEmpty() || options.host.trimmed().isEmpty()) {
        result.message = QStringLiteral("pullDirectory：localDir 与 host 均为必填");
        return result;
    }

    QString localDir;
    QString storeError;
    if (!FileService::ensureStoreDir(options.localDir, &localDir, &storeError)) {
        result.message = storeError;
        return result;
    }

    // 本地已有文件装入索引，拉取清单时用于去重/跳过
    FileIndex index(localDir);
    index.scan();
    RateLimiter limiter(0);
    FileLockRegistry locks(localDir + QStringLiteral("/.locks"), 30);

    OutboundConfig config;
    config.host = options.host;
    config.port = static_cast<quint16>(options.port);
    config.timeoutSecs = options.timeoutSecs;
    config.authKey = options.authKey;
    config.retries = options.retries;
    config.dirParallel = qBound(1, options.dirParallel, 16);
    config.orderBy = options.orderBySizeDesc ? OutboundOrder::Size : OutboundOrder::Name;
    config.orderDesc = options.orderBySizeDesc;
    config.index = &index;
    config.limiter = &limiter;

    TransferStats stats;
    TaskPlanner planner(config, 1, &locks, &stats);

    OutboundJob job;
    job.op = OutboundJob::Op::PullDir;
    job.remotePath = QDir::fromNativeSeparators(
        options.remoteDir.trimmed().isEmpty() ? QStringLiteral(".") : options.remoteDir.trimmed());
    job.localPath = localDir;

    QString jobError;
    if (!planner.setJobs({job}, &jobError)) {
        result.message = jobError;
        return result;
    }

    const bool success = runPlanner(planner, options.interrupted, &result.cancelled);

    result.pulled = static_cast<int>(stats.ok.loadRelaxed());
    result.skipped = static_cast<int>(stats.skipped.loadRelaxed());
    result.failed = static_cast<int>(stats.failed.loadRelaxed());
    result.ok = success;
    if (!result.ok && !result.cancelled) {
        result.message = QStringLiteral("目录拉取失败（exit=%1，失败 %2）")
                             .arg(planner.aggregateExitCode())
                             .arg(result.failed);
    }
    return result;
}

FileServer::PullFileResult FileServer::pullFile(const PullFileOptions &options)
{
    PullFileResult result;
    if (options.localFile.trimmed().isEmpty() || options.host.trimmed().isEmpty()
        || options.remotePath.trimmed().isEmpty()) {
        result.message = QStringLiteral("pullFile：localFile、host、remotePath 均为必填");
        return result;
    }

    const QFileInfo targetInfo(options.localFile);
    const QString localFile = targetInfo.absoluteFilePath();
    if (!QDir().mkpath(targetInfo.absolutePath())) {
        result.message = QStringLiteral("无法创建本地目录：%1").arg(targetInfo.absolutePath());
        return result;
    }

    FileLockRegistry locks(targetInfo.absolutePath() + QStringLiteral("/.locks"), 30);
    RateLimiter limiter(0);

    OutboundConfig config;
    config.host = options.host;
    config.port = static_cast<quint16>(options.port);
    config.timeoutSecs = options.timeoutSecs;
    config.authKey = options.authKey;
    config.retries = options.retries;
    config.resume = false;
    config.overwrite = true;
    config.limiter = &limiter;
    config.index = nullptr;

    TransferStats stats;
    TaskPlanner planner(config, 1, &locks, &stats);

    OutboundJob job;
    job.op = OutboundJob::Op::Pull;
    job.remotePath = QDir::fromNativeSeparators(options.remotePath.trimmed());
    job.localPath = localFile;
    job.overwrite = true;

    QString jobError;
    if (!planner.setJobs({job}, &jobError)) {
        result.message = jobError;
        return result;
    }

    result.ok = runPlanner(planner, options.interrupted, &result.cancelled);
    if (!result.ok) {
        QFile::remove(localFile + QStringLiteral(".part"));
        QFile::remove(localFile + QStringLiteral(".part.meta"));
        if (!result.cancelled) {
            result.message = QStringLiteral("文件拉取失败（exit=%1，失败 %2）")
                                 .arg(planner.aggregateExitCode())
                                 .arg(stats.failed.loadRelaxed());
        }
    }
    return result;
}

FileServer::SendFileResult FileServer::sendFile(const SendFileOptions &options)
{
    SendFileResult result;
    if (options.localFile.trimmed().isEmpty() || options.host.trimmed().isEmpty()) {
        result.message = QStringLiteral("sendFile：localFile、host 均为必填");
        return result;
    }

    const QFileInfo sourceInfo(options.localFile);
    const QString localFile = sourceInfo.absoluteFilePath();
    if (!sourceInfo.isFile()) {
        result.message = QStringLiteral("本地文件不存在：%1").arg(localFile);
        return result;
    }
    const QString remotePath = QDir::fromNativeSeparators(
        options.remotePath.trimmed().isEmpty() ? sourceInfo.fileName()
                                               : options.remotePath.trimmed());

    // 锁目录放在临时目录，避免在素材源目录里生成 .locks
    const QString lockRoot = QDir(QDir::tempPath()).filePath(QStringLiteral("FileServerLib-locks"));
    QDir().mkpath(lockRoot);
    FileLockRegistry locks(lockRoot, 30);
    RateLimiter limiter(0);

    OutboundConfig config;
    config.host = options.host;
    config.port = static_cast<quint16>(options.port);
    config.timeoutSecs = options.timeoutSecs;
    config.authKey = options.authKey;
    config.retries = options.retries;
    config.resume = false;
    config.overwrite = true;
    config.limiter = &limiter;
    config.index = nullptr;

    TransferStats stats;
    TaskPlanner planner(config, 1, &locks, &stats);

    OutboundJob job;
    job.op = OutboundJob::Op::Send;
    job.localPath = localFile;
    job.remotePath = remotePath;

    QString jobError;
    if (!planner.setJobs({job}, &jobError)) {
        result.message = jobError;
        return result;
    }

    result.ok = runPlanner(planner, options.interrupted, &result.cancelled);
    if (!result.ok && !result.cancelled) {
        result.message = QStringLiteral("文件上传失败（exit=%1，失败 %2）")
                             .arg(planner.aggregateExitCode())
                             .arg(stats.failed.loadRelaxed());
    }
    return result;
}
