#include "inbound_session.h"

#include "fileindex.h"
#include "fileservice.h"
#include "log.h"
#include "quotastate.h"
#include "ratelimiter.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpSocket>

#include <algorithm>
#include <utility>

namespace {

constexpr int kWaitSliceMs = 250;
constexpr int kBeatIntervalMs = 3000;
constexpr int kMetaFlushMs = 2000;
constexpr qint64 kMetaFlushBytes = 16LL * 1024 * 1024;
constexpr qint64 kCompatMaxPayload = 8LL * 1024 * 1024;
constexpr int kMaxPathLength = 4096;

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

/** 符号链接在 Windows 上的 size() 可能为 0，按需解析到最终目标。 */
QFileInfo contentInfo(const QString &path)
{
    const QFileInfo info(path);
    if (info.isSymLink()) {
        const QString target = info.canonicalFilePath();
        if (!target.isEmpty()) {
            const QFileInfo resolved(target);
            if (resolved.exists())
                return resolved;
        }
    }
    return info;
}

bool failWith(QString *code, QString *message, const char *codeText, const QString &text)
{
    if (code)
        *code = QString::fromLatin1(codeText);
    if (message)
        *message = text;
    return false;
}

} // namespace

InboundSession::InboundSession(qintptr descriptor, const ServerConfig &config,
                               FileLockRegistry *locks, TransferStats *stats,
                               QAtomicInteger<int> *active, QAtomicInteger<int> *shutdown)
    : m_descriptor(descriptor),
      m_config(config),
      m_taskLimiter(config.perTaskRate),
      m_locks(locks),
      m_stats(stats),
      m_active(active),
      m_shutdown(shutdown)
{
}

void InboundSession::run()
{
    struct ActiveGuard {
        QAtomicInteger<int> *counter;
        ~ActiveGuard() { counter->fetchAndAddOrdered(-1); }
    } activeGuard{m_active};

    QTcpSocket socket;
    m_socket = &socket;
    if (!socket.setSocketDescriptor(m_descriptor, QAbstractSocket::ConnectedState,
                                    QIODevice::ReadWrite)) {
        Log::warn(Log::listenerScope(), QStringLiteral("无法接管入站连接描述符"));
        return;
    }
    socket.setSocketOption(QAbstractSocket::KeepAliveOption, 1);

    m_id = Protocol::newId();
    m_transport = SdkFileTransport(
        &socket,
        SdkFileTransport::defaultLocalGuid(m_config.nodeName),
        [this](QString *codeText, QString *message) { return waitForData(codeText, message); },
        [this](QString *errorText) { return flushSocket(errorText); },
        [this](const QByteArray &bytes, QString *errorText) { return writeBytes(bytes, errorText); },
        [this](qint64 bytes) { throttle(bytes); });
    m_idleTimer.start();
    m_metaTimer.start();
    m_beatTimer.start();

    const QString scope = Log::sessionScope(m_id);
    Log::info(scope, QStringLiteral("终端接入：%1").arg(peerText()));

    QString code;
    QString message;
    QJsonObject request;
    bool isRequest = false;
    if (!handshake(&request, &isRequest, &code, &message)) {
        if (code.isEmpty())
            code = QString::fromLatin1(Protocol::ErrorCode::kBadRequest);
        if (message.isEmpty())
            message = QStringLiteral("握手失败");
        Log::warn(scope, QStringLiteral("[%1] %2").arg(code, message));
        sendErrorAndClose(code, message, false);
        socket.disconnectFromHost();
        if (socket.state() != QAbstractSocket::UnconnectedState)
            socket.waitForDisconnected(500);
        Log::debug(scope, QStringLiteral("会话结束"));
        return;
    }

    const bool requestOk = isRequest ? parseRequest(request, &code, &message)
                                     : readRequest(&request, &code, &message);

    PrepareResult prepared = PrepareResult::Failed;
    if (requestOk) {
        const QString opText = m_listMode   ? QStringLiteral("list")
                               : m_pushMode   ? QStringLiteral("push")
                               : m_deleteMode ? QStringLiteral("delete")
                               : m_rmdirMode  ? QStringLiteral("rmdir")
                                              : QStringLiteral("pull");
        Log::info(scope, QStringLiteral("请求：op=%1 path=%2").arg(opText, m_requestPath));
        if (m_listMode || m_deleteMode || m_rmdirMode)
            prepared = PrepareResult::Ready;
        else
            prepared = m_pushMode ? preparePush(request, &code, &message)
                                  : preparePull(request, &code, &message);
    }

    bool loopOk = true;
    if (requestOk && prepared == PrepareResult::Ready) {
        if (m_listMode)
            loopOk = serveList(&code, &message);
        else if (m_deleteMode)
            loopOk = serveDelete(&code, &message);
        else if (m_rmdirMode)
            loopOk = serveRmdir(&code, &message);
        else
            loopOk = m_pushMode ? receiveLoop(&code, &message) : serveLoop(&code, &message);
    }

    if (requestOk && prepared == PrepareResult::Ready && loopOk && m_listMode) {
        logListDone(QStringLiteral("ok"));
    }

    if (!requestOk || prepared == PrepareResult::Failed || !loopOk) {
        if (code.isEmpty())
            code = QString::fromLatin1(Protocol::ErrorCode::kInternal);
        if (message.isEmpty())
            message = QStringLiteral("传输失败");

        Log::warn(scope, QStringLiteral("[%1] %2").arg(code, message));
        if (m_listMode) {
            logListDone(QStringLiteral("failed"), code);
        } else {
            m_stats->failed.fetchAndAddOrdered(1);
            logFileDone(QStringLiteral("failed"), code);
        }
        sendErrorAndClose(code, message, Protocol::isRetryable(code));
    }

    if (m_file.isOpen()) {
        m_file.flush();
        m_file.close();
    }

    socket.disconnectFromHost();
    if (socket.state() != QAbstractSocket::UnconnectedState)
        socket.waitForDisconnected(500);

    Log::debug(scope, QStringLiteral("会话结束"));
}

QString InboundSession::peerText() const
{
    if (!m_socket)
        return QStringLiteral("unknown");
    return QStringLiteral("%1:%2")
        .arg(m_socket->peerAddress().toString())
        .arg(m_socket->peerPort());
}

QString InboundSession::displayPath() const
{
    if (m_finalPath.isEmpty())
        return m_requestPath;
    if (m_config.allowAnyPath)
        return m_finalPath;
    const QString relative = QDir(m_config.storeDir).relativeFilePath(m_finalPath);
    if (relative.isEmpty() || relative.startsWith(QStringLiteral("..")))
        return m_finalPath;
    return relative;
}

bool InboundSession::handshake(QJsonObject *frame, bool *isRequest, QString *code,
                               QString *message)
{
    QByteArray line;
    if (!readControlLine(&line, code, message))
        return false;

    bool ok = false;
    const QJsonObject obj = Protocol::decode(line, &ok);
    if (!ok)
        return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                        QStringLiteral("首帧不是合法 JSON"));

    if (obj.value(QStringLiteral("t")).toString() != QLatin1String("hello")) {
        // 未走 hello 的旧客户端：服务端启用鉴权时直接拒绝，否则按普通请求处理。
        if (!m_config.authKey.isEmpty())
            return failWith(code, message, Protocol::ErrorCode::kUnauthorized,
                            QStringLiteral("需要鉴权：请在客户端使用相同的 --auth-key"));
        *frame = obj;
        *isRequest = true;
        return true;
    }

    const QString id = obj.value(QStringLiteral("id")).toString();
    if (!id.isEmpty())
        m_id = id;

    if (m_config.authKey.isEmpty()) {
        // 对端带密钥但本端未启用：明确告知，客户端据此告警后继续。
        QString error;
        if (!sendJson(Protocol::helloOkMessage(m_id, false), &error))
            return failWith(code, message, Protocol::ErrorCode::kInternal, error);
        return true;
    }

    if (!obj.value(QStringLiteral("auth")).toBool(false))
        return failWith(code, message, Protocol::ErrorCode::kUnauthorized,
                        QStringLiteral("需要鉴权：请提供正确的 --auth-key"));

    const QString nonce = Protocol::newNonceHex();
    {
        QString error;
        if (!sendJson(Protocol::challengeMessage(m_id, nonce), &error))
            return failWith(code, message, Protocol::ErrorCode::kInternal, error);
    }

    QByteArray replyLine;
    if (!readControlLine(&replyLine, code, message))
        return false;

    bool replyOk = false;
    const QJsonObject reply = Protocol::decode(replyLine, &replyOk);
    if (!replyOk || reply.value(QStringLiteral("t")).toString() != QLatin1String("auth"))
        return failWith(code, message, Protocol::ErrorCode::kUnauthorized,
                        QStringLiteral("鉴权响应非法"));

    const QString expected = Protocol::hmacSha256Hex(m_config.authKey.toUtf8(),
                                                     Protocol::authMacInput(nonce));
    const QByteArray actual = QByteArray::fromHex(
        reply.value(QStringLiteral("mac")).toString().toLatin1());
    if (!Protocol::constantTimeEquals(actual, QByteArray::fromHex(expected.toLatin1()))) {
        Log::warn(Log::sessionScope(m_id), QStringLiteral("鉴权失败：密钥不匹配"));
        return failWith(code, message, Protocol::ErrorCode::kUnauthorized,
                        QStringLiteral("鉴权失败：密钥不匹配"));
    }

    QString error;
    if (!sendJson(Protocol::helloOkMessage(m_id, true), &error))
        return failWith(code, message, Protocol::ErrorCode::kInternal, error);
    Log::info(Log::sessionScope(m_id), QStringLiteral("鉴权通过：HMAC-SHA256"));
    return true;
}

bool InboundSession::readRequest(QJsonObject *request, QString *code, QString *message)
{
    QByteArray line;
    if (!readControlLine(&line, code, message))
        return false;

    bool ok = false;
    const QJsonObject obj = Protocol::decode(line, &ok);
    if (!ok)
        return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                        QStringLiteral("首帧不是合法 JSON"));

    if (!parseRequest(obj, code, message))
        return false;
    *request = obj;
    return true;
}

bool InboundSession::parseRequest(const QJsonObject &obj, QString *code, QString *message)
{
    if (obj.value(QStringLiteral("t")).toString() != QLatin1String("req"))
        return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                        QStringLiteral("首帧必须是 req"));

    const int version = obj.value(QStringLiteral("v")).toInt(0);
    if (version != 1 && version != 2 && version != 3)
        return failWith(code, message, Protocol::ErrorCode::kUnsupported,
                        QStringLiteral("协议版本不支持：%1").arg(version));

    const QString id = obj.value(QStringLiteral("id")).toString();
    if (!id.isEmpty())
        m_id = id;

    const QString op = obj.value(QStringLiteral("op")).toString();
    if (op != QLatin1String("send") && op != QLatin1String("pull")
        && op != QLatin1String("list") && op != QLatin1String("delete")
        && op != QLatin1String("rmdir"))
        return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                        QStringLiteral("未知操作：%1").arg(op));

    if ((op == QLatin1String("list") || op == QLatin1String("delete")
         || op == QLatin1String("rmdir")) && version < 2)
        return failWith(code, message, Protocol::ErrorCode::kUnsupported,
                        QStringLiteral("v1 不支持目录清单/删除"));

    const QString path = obj.value(QStringLiteral("path")).toString();
    if (path.trimmed().isEmpty())
        return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                        QStringLiteral("远端路径为空"));
    if (path.size() > kMaxPathLength)
        return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                        QStringLiteral("远端路径过长（上限 %1 字节）").arg(kMaxPathLength));

    m_protocolVersion = version;
    m_pushMode = op == QLatin1String("send");
    m_listMode = op == QLatin1String("list");
    m_deleteMode = op == QLatin1String("delete");
    m_rmdirMode = op == QLatin1String("rmdir");
    m_listHash = m_listMode && obj.value(QStringLiteral("sha")).toBool(false);
    m_requestPath = path;
    // 推送可选携带源文件 mtime（字段 mt）：提交后回写，便于对端下次比对。
    m_requestMtimeMs = m_pushMode
                           ? static_cast<qint64>(obj.value(QStringLiteral("mt")).toDouble(-1))
                           : -1;

    // 多段并行：仅 v3 且显式大于 1 时协商，超出上限按上限执行。
    m_parallel = 1;
    if (version >= 3 && obj.contains(QStringLiteral("par"))) {
        const int requested = obj.value(QStringLiteral("par")).toInt(1);
        m_parallel = qBound(Protocol::kMinParallelBlocks, requested, Protocol::kMaxParallelBlocks);
    }

    return true;
}

InboundSession::PrepareResult InboundSession::preparePush(const QJsonObject &request,
                                                          QString *code, QString *message)
{
    QString resolved;
    QString pathError;
    if (!FileService::resolveRemotePath(m_config.storeDir, m_requestPath, m_config.allowAnyPath,
                                        &resolved, &pathError)) {
        failWith(code, message, Protocol::ErrorCode::kBadRequest, pathError);
        return PrepareResult::Failed;
    }
    m_finalPath = resolved;
    m_finalRelPath = QDir(m_config.storeDir).relativeFilePath(m_finalPath);
    m_partPath = FileService::partPathFor(m_finalPath);

    m_expectedSize = static_cast<qint64>(request.value(QStringLiteral("size")).toDouble(-1));
    m_expectedSha = request.value(QStringLiteral("sha256")).toString().trimmed().toLower();
    if (m_expectedSize < 0 || m_expectedSha.isEmpty()) {
        failWith(code, message, Protocol::ErrorCode::kBadRequest,
                 QStringLiteral("推送请求缺少 size 或 sha256"));
        return PrepareResult::Failed;
    }
    m_overwrite = request.value(QStringLiteral("overwrite")).toBool(false);

    m_lock = m_locks->tryLock(m_finalPath);
    if (!m_lock.isLocked()) {
        failWith(code, message, Protocol::ErrorCode::kBusyFile,
                 QStringLiteral("目标文件正被其它会话写入：%1").arg(displayPath()));
        return PrepareResult::Failed;
    }

    const bool finalExists = QFileInfo::exists(m_finalPath);
    if (finalExists && !m_overwrite) {
        QString existingHash;
        QString hashError;
        if (!hashWithBeats(m_finalPath, QStringLiteral("hash"), &existingHash, &hashError)) {
            failWith(code, message,
                     m_shutdown->loadAcquire() != 0 ? Protocol::ErrorCode::kAborted
                                                    : Protocol::ErrorCode::kIoError,
                     hashError);
            return PrepareResult::Failed;
        }
        if (existingHash.compare(m_expectedSha, Qt::CaseInsensitive) == 0) {
            Log::info(Log::sessionScope(m_id),
                      QStringLiteral("同名处理：策略=跳过 原因=哈希一致 结果=直接完成"));
            applyRequestMtime();
            if (!sendOk(true, true)) {
                failWith(code, message, Protocol::ErrorCode::kAborted,
                         QStringLiteral("回写 ok 失败"));
                return PrepareResult::Failed;
            }
            m_stats->skipped.fetchAndAddOrdered(1);
            logFileDone(QStringLiteral("skipped"));
            return PrepareResult::Completed;
        }
        failWith(code, message, Protocol::ErrorCode::kExists,
                 QStringLiteral("目标文件已存在且内容不同：%1（如需覆盖请在对端启用 --overwrite）")
                     .arg(displayPath()));
        return PrepareResult::Failed;
    }

    // 配额预检：按「最终文件新增字节」计算，覆盖同名文件时先扣除旧占用。
    m_replacedBytes = finalExists ? QFileInfo(m_finalPath).size() : 0;
    if (m_config.quota && m_config.quota->enabled()) {
        QString scope;
        QString quotaMessage;
        if (!m_config.quota->check(m_finalRelPath, m_expectedSize, m_replacedBytes, &scope,
                                   &quotaMessage)) {
            Log::warn(Log::sessionScope(m_id),
                      QStringLiteral("[quota_exceeded] scope=%1 %2，拒绝接收")
                          .arg(scope, quotaMessage));
            failWith(code, message, Protocol::ErrorCode::kQuotaExceeded, quotaMessage);
            return PrepareResult::Failed;
        }
    }

    // 块模式下 planResume 会立即创建并补齐 .part，必须先保证父目录存在。
    QString dirError;
    if (!FileService::ensureParentDir(m_finalPath, &dirError)) {
        failWith(code, message, Protocol::ErrorCode::kIoError, dirError);
        return PrepareResult::Failed;
    }

    FileService::ResumePlan plan;
    QString resumeError;
    const bool blockMode = m_protocolVersion >= 3
                           && request.value(QStringLiteral("resume")).toBool(true);
    if (!FileService::planResume(m_finalPath, m_expectedSize, m_expectedSha, true, blockMode,
                                 &plan, &resumeError)) {
        failWith(code, message, Protocol::ErrorCode::kIoError, resumeError);
        return PrepareResult::Failed;
    }

    if (plan.action == FileService::ResumePlan::Action::AlreadyComplete) {
        QString commitError;
        const FileService::CommitStatus status =
            FileService::commitPart(m_partPath, m_finalPath, m_overwrite, &commitError);
        if (status == FileService::CommitStatus::Exists) {
            failWith(code, message, Protocol::ErrorCode::kExists, commitError);
            return PrepareResult::Failed;
        }
        if (status != FileService::CommitStatus::Ok) {
            failWith(code, message, Protocol::ErrorCode::kIoError, commitError);
            return PrepareResult::Failed;
        }
        FileService::removeIfExists(FileService::metaPathFor(m_finalPath), nullptr);
        applyRequestMtime();
        accountCommittedBytes();
        if (m_config.index)
            m_config.index->add(m_finalPath);
        Log::info(Log::sessionScope(m_id),
                  QStringLiteral("同名处理：策略=跳过 原因=临时文件已完整 结果=直接落盘"));
        if (!sendOk(true, true)) {
            failWith(code, message, Protocol::ErrorCode::kAborted,
                     QStringLiteral("回写 ok 失败"));
            return PrepareResult::Failed;
        }
        m_stats->skipped.fetchAndAddOrdered(1);
        logFileDone(QStringLiteral("skipped"));
        return PrepareResult::Completed;
    }

    m_blockMode = blockMode && plan.action != FileService::ResumePlan::Action::AlreadyComplete;
    m_blocks = plan.map;
    m_blockPos.clear();
    if (m_blockMode && m_parallel > 1) {
        m_blockPos.fill(0, static_cast<int>(m_blocks.blockCount));
        for (qint64 i = 0; i < m_blocks.blockCount; ++i) {
            if (FileService::blockComplete(m_blocks, i))
                m_blockPos[static_cast<int>(i)] = FileService::blockLength(m_blocks, i);
        }
    }
    m_startOffset = plan.offset;
    if (m_blockMode) {
        m_written = 0;
        const qint64 first = FileService::firstIncompleteBlock(m_blocks);
        m_expectOffset = first < m_blocks.blockCount
                             ? FileService::blockOffset(m_blocks, first)
                             : m_expectedSize;
    } else {
        m_written = m_startOffset;
        m_expectOffset = m_startOffset;
    }

    const qint64 pending = m_blockMode
                               ? m_expectedSize - FileService::completeBytes(m_blocks)
                               : m_expectedSize - m_startOffset;
    QString spaceError;
    if (!FileService::checkDiskSpace(m_finalPath, pending, &spaceError)) {
        failWith(code, message, Protocol::ErrorCode::kNoSpace, spaceError);
        return PrepareResult::Failed;
    }

    m_file.setFileName(m_partPath);
    QIODevice::OpenMode mode = QIODevice::WriteOnly;
    if (m_blockMode)
        mode = QIODevice::ReadWrite;
    else
        mode |= m_startOffset > 0 ? QIODevice::Append : QIODevice::Truncate;
    if (!m_file.open(mode)) {
        failWith(code, message, Protocol::ErrorCode::kIoError,
                 QStringLiteral("无法写入临时文件：%1（%2）")
                     .arg(m_partPath, m_file.errorString()));
        return PrepareResult::Failed;
    }

    if (m_expectedSize > 0) {
        m_metaWritten = true;
        m_lastMetaOffset = -1;
        QString metaError;
        if (!updateMeta(true, &metaError)) {
            failWith(code, message, Protocol::ErrorCode::kIoError, metaError);
            return PrepareResult::Failed;
        }
    }

    QString sendError;
    if (!sendJson(Protocol::readyMessage(
                      m_protocolVersion, m_id, m_expectedSize, m_expectedSha, m_startOffset,
                      m_config.chunkSize, m_blockMode ? FileService::encodeBlocks(m_blocks)
                                                      : QString(),
                      m_blockMode ? m_blocks.blockSize : 0,
                      m_blockMode ? m_parallel : 1),
                  &sendError)) {
        failWith(code, message, Protocol::ErrorCode::kAborted, sendError);
        return PrepareResult::Failed;
    }

    const QString scope = Log::sessionScope(m_id);
    if (m_blockMode && FileService::completeBlockCount(m_blocks) > 0) {
        Log::info(scope, QStringLiteral("块级续传：已完成 %1/%2 块（%3），本次接收 %4")
                             .arg(FileService::completeBlockCount(m_blocks))
                             .arg(m_blocks.blockCount)
                             .arg(formatBytes(FileService::completeBytes(m_blocks)),
                                  formatBytes(pending)));
    }
    if (m_blockMode && m_parallel > 1)
        Log::info(scope, QStringLiteral("块级多段并行：%1 段（接收）").arg(m_parallel));
    if (m_startOffset > 0) {
        Log::info(scope, QStringLiteral("续传决策：offset=%1（%2）")
                             .arg(m_startOffset)
                             .arg(plan.reason));
    } else if (!plan.reason.isEmpty()) {
        Log::info(scope, QStringLiteral("续传重置：%1").arg(plan.reason));
    }
    Log::info(scope, QStringLiteral("开始接收 %1：%2，续传起点=%3")
                         .arg(displayPath(), formatBytes(m_expectedSize))
                         .arg(m_startOffset));
    return PrepareResult::Ready;
}

InboundSession::PrepareResult InboundSession::preparePull(const QJsonObject &request,
                                                          QString *code, QString *message)
{
    QString resolved;
    QString pathError;
    if (!FileService::resolveRemotePath(m_config.storeDir, m_requestPath, m_config.allowAnyPath,
                                        &resolved, &pathError)) {
        failWith(code, message, Protocol::ErrorCode::kBadRequest, pathError);
        return PrepareResult::Failed;
    }
    m_finalPath = resolved;

    const QFileInfo info = contentInfo(m_finalPath);
    if (!info.exists() || !info.isFile()) {
        failWith(code, message, Protocol::ErrorCode::kNotFound,
                 QStringLiteral("远端文件不存在：%1").arg(displayPath()));
        return PrepareResult::Failed;
    }
    m_expectedSize = info.size();

    QString hashError;
    if (!hashWithBeats(m_finalPath, QStringLiteral("hash"), &m_expectedSha, &hashError)) {
        failWith(code, message,
                 m_shutdown->loadAcquire() != 0 ? Protocol::ErrorCode::kAborted
                                                : Protocol::ErrorCode::kIoError,
                 hashError);
        return PrepareResult::Failed;
    }

    m_file.setFileName(m_finalPath);
    if (!m_file.open(QIODevice::ReadOnly)) {
        failWith(code, message, Protocol::ErrorCode::kIoError,
                 QStringLiteral("无法读取远端文件：%1（%2）")
                     .arg(m_finalPath, m_file.errorString()));
        return PrepareResult::Failed;
    }

    m_blockMode = m_protocolVersion >= 3;
    m_blocks = FileService::makeBlockMap(m_expectedSize);

    qint64 offset = static_cast<qint64>(request.value(QStringLiteral("offset")).toDouble(0));
    if (!request.value(QStringLiteral("resume")).toBool(true))
        offset = 0;

    if (m_blockMode) {
        // 对端位图只是提示：只有 size/sha/块大小完全一致时才采纳，否则发送全量。
        const qint64 metaSize =
            static_cast<qint64>(request.value(QStringLiteral("msize")).toDouble(-1));
        const QString metaSha = request.value(QStringLiteral("msha")).toString().trimmed().toLower();
        const qint64 blockSize =
            static_cast<qint64>(request.value(QStringLiteral("block")).toDouble(0));
        const bool resume = request.value(QStringLiteral("resume")).toBool(true);
        if (resume && metaSize == m_expectedSize
            && metaSha.compare(m_expectedSha, Qt::CaseInsensitive) == 0
            && blockSize == m_blocks.blockSize) {
            FileService::BlockMap hint = m_blocks;
            if (FileService::decodeBlocks(request.value(QStringLiteral("blocks")).toString(),
                                          &hint))
                m_blocks = hint;
        }
        offset = FileService::contiguousBytes(m_blocks);
        m_written = 0;
        const qint64 first = FileService::firstIncompleteBlock(m_blocks);
        m_expectOffset = first < m_blocks.blockCount
                             ? FileService::blockOffset(m_blocks, first)
                             : m_expectedSize;
    } else {
        offset = qBound<qint64>(0, offset, m_expectedSize);
        m_written = offset;
        m_expectOffset = offset;
    }

    if (!m_blockMode && !m_file.seek(offset)) {
        failWith(code, message, Protocol::ErrorCode::kIoError,
                 QStringLiteral("无法定位读取位置：%1").arg(offset));
        return PrepareResult::Failed;
    }

    m_startOffset = offset;

    QString sendError;
    if (!sendJson(Protocol::readyMessage(
                      m_protocolVersion, m_id, m_expectedSize, m_expectedSha, offset,
                      m_config.chunkSize, m_blockMode ? FileService::encodeBlocks(m_blocks)
                                                      : QString(),
                      m_blockMode ? m_blocks.blockSize : 0,
                      m_blockMode ? m_parallel : 1),
                  &sendError)) {
        failWith(code, message, Protocol::ErrorCode::kAborted, sendError);
        return PrepareResult::Failed;
    }

    const QString scope = Log::sessionScope(m_id);
    if (m_blockMode && m_parallel > 1)
        Log::info(scope, QStringLiteral("块级多段并行：%1 段（下发）").arg(m_parallel));
    if (m_blockMode && FileService::completeBlockCount(m_blocks) > 0) {
        Log::info(scope, QStringLiteral("块级续传：对端已完成 %1/%2 块（%3），本次下发 %4")
                             .arg(FileService::completeBlockCount(m_blocks))
                             .arg(m_blocks.blockCount)
                             .arg(formatBytes(FileService::completeBytes(m_blocks)),
                                  formatBytes(m_expectedSize
                                              - FileService::completeBytes(m_blocks))));
    } else if (offset > 0) {
        Log::info(scope, QStringLiteral("续传决策：offset=%1（对端已有部分数据）").arg(offset));
    }
    Log::info(scope, QStringLiteral("开始下发 %1：%2，起点=%3")
                         .arg(displayPath(), formatBytes(m_expectedSize))
                         .arg(offset));
    return PrepareResult::Ready;
}

bool InboundSession::serveList(QString *code, QString *message)
{
    QString resolved;
    QString pathError;
    // "." 表示 store-dir 同步根：目录同步（--pull-dir .=本地目录）需要以同步根作为远端目录
    if (m_requestPath.trimmed() == QLatin1String(".")) {
        resolved = QDir(m_config.storeDir).absolutePath();
    } else if (!FileService::resolveRemotePath(m_config.storeDir, m_requestPath,
                                               m_config.allowAnyPath, &resolved, &pathError)) {
        return failWith(code, message, Protocol::ErrorCode::kBadRequest, pathError);
    }

    m_finalPath = resolved;
    const QFileInfo info(m_finalPath);
    if (!info.exists())
        return failWith(code, message, Protocol::ErrorCode::kNotFound,
                        QStringLiteral("远端目录不存在：%1").arg(displayPath()));
    if (!info.isDir())
        return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                        QStringLiteral("目录清单目标不是目录：%1").arg(displayPath()));

    QStringList files;
    QDirIterator it(m_finalPath, QDir::Files | QDir::Hidden | QDir::System,
                    QDirIterator::Subdirectories
                        | (m_config.followLinks ? QDirIterator::FollowSymlinks
                                                : QDirIterator::NoIteratorFlags));
    while (it.hasNext()) {
        const QString filePath = it.next();
        if (filePath.endsWith(QLatin1String(".part"))
            || filePath.endsWith(QLatin1String(".part.meta")))
            continue;
        // 默认跳过符号链接（含指向文件的链接），--follow-links 时才按其目标收录。
        if (!m_config.followLinks && QFileInfo(filePath).isSymLink())
            continue;
        // <store-dir>/.locks 是跨进程锁目录，不属于对外可见的业务文件。
        if (QDir::fromNativeSeparators(filePath).contains(QLatin1String("/.locks/")))
            continue;
        files.append(filePath);
    }
    std::sort(files.begin(), files.end());

    const QDir root(m_finalPath);
    QString error;
    for (const QString &filePath : files) {
        const QString relative = QDir::fromNativeSeparators(root.relativeFilePath(filePath));
        const QFileInfo fileInfo = contentInfo(filePath);
        const qint64 size = fileInfo.size();
        QString sha;
        if (m_listHash) {
            QString hashError;
            // 边算边发 beat，避免大文件哈希期间对端判定空闲超时。
            if (!hashWithBeats(filePath, QStringLiteral("list_hash"), &sha, &hashError))
                sha.clear(); // 读取失败时退化为 size+mtime 判定，不中断清单
        }
        if (!sendJson(Protocol::entryMessage(m_id, relative, size,
                                             fileInfo.lastModified().toMSecsSinceEpoch(), sha),
                      &error)) {
            failWith(code, message, Protocol::ErrorCode::kTimeout,
                     QStringLiteral("写入清单条目失败：%1").arg(error));
            return false;
        }
        ++m_listCount;
        // 大量条目时主动背压，避免把 socket 缓冲堆到内存里。
        if (m_socket && m_socket->bytesToWrite() > Protocol::kThrottleBytes
            && !flushSocket(&error)) {
            failWith(code, message, Protocol::ErrorCode::kTimeout,
                     QStringLiteral("写入清单条目失败：%1").arg(error));
            return false;
        }
    }

    if (!sendJson(Protocol::listEndMessage(m_id, m_listCount), &error)
        || !flushSocket(&error)) {
        failWith(code, message, Protocol::ErrorCode::kTimeout,
                 QStringLiteral("写入清单结束帧失败：%1").arg(error));
        return false;
    }

    Log::info(Log::sessionScope(m_id),
              QStringLiteral("目录清单：%1 共 %2 个文件").arg(displayPath()).arg(m_listCount));
    return true;
}

bool InboundSession::receiveLoop(QString *code, QString *message)
{
    const qint64 maxPayload =
        m_protocolVersion >= 2 ? static_cast<qint64>(Protocol::kMaxPayload) : kCompatMaxPayload;
    qint64 expectedSeq = 1;

    for (;;) {
        QByteArray line;
        if (!readControlLine(&line, code, message))
            return false;

        bool ok = false;
        const QJsonObject obj = Protocol::decode(line, &ok);
        if (!ok)
            return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                            QStringLiteral("控制帧不是合法 JSON"));

        const QString type = obj.value(QStringLiteral("t")).toString();
        if (type == QLatin1String("beat"))
            continue;
        if (type == QLatin1String("cancel")) {
            return failWith(code, message, Protocol::ErrorCode::kAborted,
                            obj.value(QStringLiteral("reason"))
                                .toString(QStringLiteral("对端取消传输")));
        }
        if (type == QLatin1String("done"))
            return finishReceive(obj, code, message);
        if (type != QLatin1String("data"))
            return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                            QStringLiteral("接收数据时收到非法报文：%1").arg(type));

        const qint64 offset = static_cast<qint64>(obj.value(QStringLiteral("offset")).toDouble(-1));
        const qint64 length = static_cast<qint64>(obj.value(QStringLiteral("len")).toDouble(-1));
        const qint64 seq =
            static_cast<qint64>(obj.value(QStringLiteral("seq")).toDouble(expectedSeq));

        if (length <= 0 || length > maxPayload)
            return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                            QStringLiteral("数据帧长度非法：%1").arg(length));

        // 多段并行：允许跨块乱序，但仍要求块内顺序且不重复写已完成块。
        const bool parallel = m_blockMode && m_parallel > 1;
        qint64 blockIndex = -1;
        qint64 blockEnd = 0;
        if (parallel) {
            if (offset < 0 || offset >= m_expectedSize)
                return failWith(code, message, Protocol::ErrorCode::kRangeInvalid,
                                QStringLiteral("数据偏移越界：%1").arg(offset));
            blockIndex = offset / m_blocks.blockSize;
            const qint64 blockStart = FileService::blockOffset(m_blocks, blockIndex);
            blockEnd = blockStart + FileService::blockLength(m_blocks, blockIndex);
            if (FileService::blockComplete(m_blocks, blockIndex))
                return failWith(code, message, Protocol::ErrorCode::kFrameCorrupt,
                                QStringLiteral("重复写入已完成块：index=%1").arg(blockIndex));
            const qint64 expect = blockStart + m_blockPos.at(static_cast<int>(blockIndex));
            if (offset != expect)
                return failWith(code, message, Protocol::ErrorCode::kFrameCorrupt,
                                QStringLiteral("数据偏移不连续：期望 %1，收到 %2")
                                    .arg(expect)
                                    .arg(offset));
            if (offset + length > blockEnd)
                return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                                QStringLiteral("数据帧跨越块边界：offset=%1 len=%2 blockEnd=%3")
                                    .arg(offset)
                                    .arg(length)
                                    .arg(blockEnd));
        } else {
            const qint64 expect = m_blockMode ? m_expectOffset : m_written;
            if (offset != expect)
                return failWith(code, message, Protocol::ErrorCode::kFrameCorrupt,
                                QStringLiteral("数据偏移不连续：期望 %1，收到 %2")
                                    .arg(expect)
                                    .arg(offset));
            if (m_blockMode) {
                const qint64 index = m_expectOffset / m_blocks.blockSize;
                const qint64 end = FileService::blockOffset(m_blocks, index)
                                   + FileService::blockLength(m_blocks, index);
                if (m_expectOffset + length > end)
                    return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                                    QStringLiteral("数据帧跨越块边界：offset=%1 len=%2 blockEnd=%3")
                                        .arg(m_expectOffset)
                                        .arg(length)
                                        .arg(end));
            }
        }
        if (m_written + length > m_expectedSize)
            return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                            QStringLiteral("数据超出声明大小：%1 + %2 > %3")
                                .arg(m_written)
                                .arg(length)
                                .arg(m_expectedSize));

        QByteArray payload;
        if (!readPayload(length, &payload, code, message))
            return false;

        if (m_protocolVersion >= 2) {
            const QString expectedCrc = obj.value(QStringLiteral("crc32")).toString();
            if (expectedCrc.isEmpty())
                return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                                QStringLiteral("v2 数据帧缺少 crc32"));
            if (Protocol::crc32Hex(payload).compare(expectedCrc, Qt::CaseInsensitive) != 0)
                return failWith(code, message, Protocol::ErrorCode::kFrameCorrupt,
                                QStringLiteral("数据帧 CRC 校验失败（seq=%1 offset=%2）")
                                    .arg(seq)
                                    .arg(offset));
        }

        if (m_blockMode && !m_file.seek(offset)) {
            return failWith(code, message, Protocol::ErrorCode::kIoError,
                            QStringLiteral("无法定位临时文件写入位置：%1（%2）")
                                .arg(offset)
                                .arg(m_file.errorString()));
        }

        qint64 written = 0;
        while (written < payload.size()) {
            const qint64 n = m_file.write(payload.constData() + written,
                                          payload.size() - written);
            if (n <= 0) {
                return failWith(code, message, Protocol::ErrorCode::kIoError,
                                QStringLiteral("写入临时文件失败：%1（%2）")
                                    .arg(m_partPath, m_file.errorString()));
            }
            written += n;
        }

        m_written += payload.size();
        if (m_blockMode) {
            if (parallel) {
                qint64 &pos = m_blockPos[static_cast<int>(blockIndex)];
                pos += payload.size();
                if (pos == FileService::blockLength(m_blocks, blockIndex))
                    FileService::setBlockComplete(m_blocks, blockIndex);
            } else {
                m_expectOffset += payload.size();
                const qint64 index = offset / m_blocks.blockSize;
                const qint64 end = FileService::blockOffset(m_blocks, index)
                                   + FileService::blockLength(m_blocks, index);
                if (m_expectOffset == end) {
                    FileService::setBlockComplete(m_blocks, index);
                    const qint64 next = FileService::firstIncompleteBlock(m_blocks);
                    m_expectOffset = next < m_blocks.blockCount
                                         ? FileService::blockOffset(m_blocks, next)
                                         : m_expectedSize;
                }
            }
        }
        ++m_frames;
        ++expectedSeq;

        QString metaError;
        if (!updateMeta(false, &metaError))
            return failWith(code, message, Protocol::ErrorCode::kIoError, metaError);
    }
}

bool InboundSession::serveLoop(QString *code, QString *message)
{
    const int chunk =
        qBound<int>(Protocol::kMinChunk, m_config.chunkSize, Protocol::kMaxPayload);
    qint64 seq = 0;

    if (m_blockMode && m_parallel > 1) {
        // 多段并行：同时推进最多 m_parallel 个缺失块，每轮给每段发一个 chunk。
        struct Segment {
            qint64 index = 0;
            qint64 pos = 0;
            qint64 end = 0;
        };
        QVector<Segment> segments;
        auto appendSegment = [this, &segments](qint64 index) {
            const qint64 start = FileService::blockOffset(m_blocks, index);
            Segment seg;
            seg.index = index;
            seg.pos = start;
            seg.end = start + FileService::blockLength(m_blocks, index);
            segments.append(seg);
        };
        for (qint64 i = 0; i < m_blocks.blockCount && segments.size() < m_parallel; ++i) {
            if (!FileService::blockComplete(m_blocks, i))
                appendSegment(i);
        }

        while (!segments.isEmpty()) {
            if (m_shutdown->loadAcquire() != 0)
                return failWith(code, message, Protocol::ErrorCode::kAborted,
                                QStringLiteral("服务端正在停止，会话中止"));

            for (int s = 0; s < segments.size();) {
                Segment &seg = segments[s];
                if (seg.pos >= seg.end) {
                    FileService::setBlockComplete(m_blocks, seg.index);
                    segments.remove(s);
                    continue;
                }

                const qint64 length = qMin<qint64>(chunk, seg.end - seg.pos);
                if (!m_file.seek(seg.pos))
                    return failWith(code, message, Protocol::ErrorCode::kIoError,
                                    QStringLiteral("无法定位读取位置：%1").arg(seg.pos));

                QByteArray payload;
                payload.reserve(static_cast<int>(length));
                while (payload.size() < length) {
                    const QByteArray part = m_file.read(length - payload.size());
                    if (part.isEmpty())
                        break;
                    payload.append(part);
                }
                if (payload.size() != length)
                    return failWith(code, message, Protocol::ErrorCode::kIoError,
                                    QStringLiteral("读取源文件失败：%1（%2）")
                                        .arg(displayPath(), m_file.errorString()));

                QString sendError;
                if (!sendDataFrame(payload, seg.pos, ++seq, &sendError))
                    return failWith(code, message, Protocol::ErrorCode::kAborted, sendError);

                seg.pos += length;
                m_written += length;
                ++s;
            }

            // 补充段：跳过已完成和已在段列表中的块。
            while (segments.size() < m_parallel) {
                qint64 next = -1;
                for (qint64 i = 0; i < m_blocks.blockCount; ++i) {
                    if (FileService::blockComplete(m_blocks, i))
                        continue;
                    bool active = false;
                    for (const Segment &seg : segments) {
                        if (seg.index == i) {
                            active = true;
                            break;
                        }
                    }
                    if (!active) {
                        next = i;
                        break;
                    }
                }
                if (next < 0)
                    break;
                appendSegment(next);
            }
        }
    } else if (m_blockMode) {
        auto nextIncomplete = [this](qint64 from) {
            for (qint64 i = from; i < m_blocks.blockCount; ++i) {
                if (!FileService::blockComplete(m_blocks, i))
                    return i;
            }
            return m_blocks.blockCount;
        };

        qint64 index = nextIncomplete(0);
        while (index < m_blocks.blockCount) {
            if (m_shutdown->loadAcquire() != 0)
                return failWith(code, message, Protocol::ErrorCode::kAborted,
                                QStringLiteral("服务端正在停止，会话中止"));

            const qint64 start = FileService::blockOffset(m_blocks, index);
            const qint64 end = start + FileService::blockLength(m_blocks, index);
            if (!m_file.seek(start))
                return failWith(code, message, Protocol::ErrorCode::kIoError,
                                QStringLiteral("无法定位读取位置：%1").arg(start));

            qint64 pos = start;
            while (pos < end) {
                const qint64 length = qMin<qint64>(chunk, end - pos);
                QByteArray payload;
                payload.reserve(static_cast<int>(length));
                while (payload.size() < length) {
                    const QByteArray part = m_file.read(length - payload.size());
                    if (part.isEmpty())
                        break;
                    payload.append(part);
                }
                if (payload.size() != length)
                    return failWith(code, message, Protocol::ErrorCode::kIoError,
                                    QStringLiteral("读取源文件失败：%1（%2）")
                                        .arg(displayPath(), m_file.errorString()));

                QString sendError;
                if (!sendDataFrame(payload, pos, ++seq, &sendError))
                    return failWith(code, message, Protocol::ErrorCode::kAborted, sendError);

                pos += length;
                m_written += length;
            }

            index = nextIncomplete(index + 1);
        }
    } else {
        while (m_written < m_expectedSize) {
            if (m_shutdown->loadAcquire() != 0)
                return failWith(code, message, Protocol::ErrorCode::kAborted,
                                QStringLiteral("服务端正在停止，会话中止"));

            const qint64 remaining = m_expectedSize - m_written;
            const qint64 length = qMin<qint64>(chunk, remaining);

            QByteArray payload;
            payload.reserve(static_cast<int>(length));
            while (payload.size() < length) {
                const QByteArray part = m_file.read(length - payload.size());
                if (part.isEmpty())
                    break;
                payload.append(part);
            }
            if (payload.size() != length)
                return failWith(code, message, Protocol::ErrorCode::kIoError,
                                QStringLiteral("读取源文件失败：%1（%2）")
                                    .arg(displayPath(), m_file.errorString()));

            QString sendError;
            if (!sendDataFrame(payload, m_written, ++seq, &sendError))
                return failWith(code, message, Protocol::ErrorCode::kAborted, sendError);

            m_written += length;
        }
    }

    QString error;
    if (!flushSocket(&error))
        return failWith(code, message, Protocol::ErrorCode::kAborted, error);

    if (m_protocolVersion >= 2) {
        if (!sendJson(Protocol::doneMessage(m_id, m_expectedSize, m_expectedSha, seq), &error))
            return failWith(code, message, Protocol::ErrorCode::kAborted, error);
        if (!flushSocket(&error))
            return failWith(code, message, Protocol::ErrorCode::kAborted, error);

        for (;;) {
            QByteArray line;
            if (!readControlLine(&line, code, message))
                return false;
            bool ok = false;
            const QJsonObject obj = Protocol::decode(line, &ok);
            if (!ok)
                return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                                QStringLiteral("等待 ok 时收到非法 JSON"));
            const QString type = obj.value(QStringLiteral("t")).toString();
            if (type == QLatin1String("beat"))
                continue;
            if (type == QLatin1String("ok"))
                break;
            if (type == QLatin1String("error")) {
                const QByteArray peerCode =
                    obj.value(QStringLiteral("code")).toString().toLatin1();
                return failWith(code, message,
                                peerCode.isEmpty() ? Protocol::ErrorCode::kIoError
                                                   : peerCode.constData(),
                                obj.value(QStringLiteral("msg"))
                                    .toString(QStringLiteral("对端拒绝接收")));
            }
            if (type == QLatin1String("cancel")) {
                return failWith(code, message, Protocol::ErrorCode::kAborted,
                                obj.value(QStringLiteral("reason"))
                                    .toString(QStringLiteral("对端取消传输")));
            }
            return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                            QStringLiteral("等待 ok 时收到非法报文：%1").arg(type));
        }
    } else {
        // v1 语义：服务端发完 data 后直接回 ok（无 done、无对端确认）
        if (!sendOk(false, true))
            return failWith(code, message, Protocol::ErrorCode::kAborted,
                            QStringLiteral("回写 ok 失败"));
    }

    if (!flushSocket(&error))
        return failWith(code, message, Protocol::ErrorCode::kAborted, error);

    m_stats->ok.fetchAndAddOrdered(1);
    m_stats->bytes.fetchAndAddOrdered(m_expectedSize);
    logFileDone(QStringLiteral("ok"));
    Log::info(Log::sessionScope(m_id), QStringLiteral("下发完成：%1（%2）")
                                           .arg(displayPath(), formatBytes(m_expectedSize)));
    return true;
}

bool InboundSession::finishReceive(const QJsonObject &done, QString *code, QString *message)
{
    if (m_blockMode) {
        if (!FileService::allBlocksComplete(m_blocks))
            return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                            QStringLiteral("数据不完整：已完成 %1/%2 块")
                                .arg(FileService::completeBlockCount(m_blocks))
                                .arg(m_blocks.blockCount));
    } else if (m_written != m_expectedSize) {
        return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                        QStringLiteral("数据不完整：已接收 %1 字节，期望 %2 字节")
                            .arg(m_written)
                            .arg(m_expectedSize));
    }

    const QString doneSha = done.value(QStringLiteral("sha256")).toString().trimmed().toLower();
    if (!doneSha.isEmpty() && doneSha.compare(m_expectedSha, Qt::CaseInsensitive) != 0)
        return failWith(code, message, Protocol::ErrorCode::kHashMismatch,
                        QStringLiteral("对端 done 中的 SHA-256 与请求不一致"));

    QString error;
    if (!FileService::syncFile(m_file, &error))
        return failWith(code, message, Protocol::ErrorCode::kIoError, error);
    m_file.close();

    if (m_metaWritten && !updateMeta(true, &error))
        return failWith(code, message, Protocol::ErrorCode::kIoError, error);

    QString hash;
    if (!hashWithBeats(m_partPath, QStringLiteral("verify"), &hash, &error))
        return failWith(code, message,
                        m_shutdown->loadAcquire() != 0 ? Protocol::ErrorCode::kAborted
                                                       : Protocol::ErrorCode::kIoError,
                        error);

    if (hash.compare(m_expectedSha, Qt::CaseInsensitive) != 0) {
        QString resetError;
        FileService::truncateFile(m_partPath, 0, &resetError);
        FileService::PartMeta meta;
        meta.v = 3;
        meta.size = m_expectedSize;
        meta.sha256 = m_expectedSha;
        meta.chunk = m_config.chunkSize;
        meta.verified = 0;
        meta.blockSize = FileService::blockSizeFor(m_expectedSize);
        meta.blocks = FileService::encodeBlocks(
            FileService::makeBlockMap(m_expectedSize, meta.blockSize));
        FileService::writeMeta(m_finalPath, meta, nullptr);
        return failWith(code, message, Protocol::ErrorCode::kHashMismatch,
                        QStringLiteral("完整性校验失败（期望=%1，实际=%2）")
                            .arg(m_expectedSha, hash));
    }
    Log::info(Log::sessionScope(m_id), QStringLiteral("SHA-256 校验通过"));

    const FileService::CommitStatus status =
        FileService::commitPart(m_partPath, m_finalPath, m_overwrite, &error);
    if (status == FileService::CommitStatus::Exists)
        return failWith(code, message, Protocol::ErrorCode::kExists, error);
    if (status != FileService::CommitStatus::Ok)
        return failWith(code, message, Protocol::ErrorCode::kIoError, error);

    FileService::removeIfExists(FileService::metaPathFor(m_finalPath), nullptr);
    applyRequestMtime();
    accountCommittedBytes();
    if (m_config.index)
        m_config.index->add(m_finalPath);

    m_stats->ok.fetchAndAddOrdered(1);
    m_stats->bytes.fetchAndAddOrdered(m_expectedSize);
    logFileDone(QStringLiteral("ok"));
    Log::info(Log::sessionScope(m_id), QStringLiteral("接收完成：%1（%2）")
                                           .arg(displayPath(), formatBytes(m_expectedSize)));

    if (!sendOk(false, true))
        return failWith(code, message, Protocol::ErrorCode::kAborted,
                        QStringLiteral("回写 ok 失败"));
    if (!flushSocket(&error))
        return failWith(code, message, Protocol::ErrorCode::kAborted, error);
    return true;
}

void InboundSession::applyRequestMtime()
{
    if (m_requestMtimeMs < 0 || m_finalPath.isEmpty())
        return;

    QFile target(m_finalPath);
    if (!target.open(QIODevice::ReadWrite)) {
        Log::warn(Log::sessionScope(m_id),
                  QStringLiteral("回写 mtime 失败（无法打开）：%1").arg(displayPath()));
        return;
    }
    if (!target.setFileTime(QDateTime::fromMSecsSinceEpoch(m_requestMtimeMs),
                            QFileDevice::FileModificationTime))
        Log::warn(Log::sessionScope(m_id),
                  QStringLiteral("回写 mtime 失败：%1").arg(displayPath()));
}

bool InboundSession::serveDelete(QString *code, QString *message)
{
    const QString scope = Log::sessionScope(m_id);

    QString resolved;
    QString pathError;
    if (!FileService::resolveRemotePath(m_config.storeDir, m_requestPath, m_config.allowAnyPath,
                                        &resolved, &pathError))
        return failWith(code, message, Protocol::ErrorCode::kBadRequest, pathError);
    m_finalPath = resolved;
    m_finalRelPath = QDir(m_config.storeDir).relativeFilePath(m_finalPath);

    // 与写入互斥：目标正被其它会话占用时不删。
    m_lock = m_locks->tryLock(resolved);
    if (!m_lock.isLocked())
        return failWith(code, message, Protocol::ErrorCode::kBusyFile,
                        QStringLiteral("目标文件正被占用"));

    const QFileInfo info(resolved);
    bool existed = false;
    if (info.exists()) {
        // 只删普通文件；目录与符号链接拒绝，避免误删链接目标。
        if (info.isDir() || info.isSymLink())
            return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                            QStringLiteral("只能删除普通文件"));
        const qint64 oldSize = info.size();
        QString removeError;
        if (!FileService::removeIfExists(resolved, &removeError))
            return failWith(code, message, Protocol::ErrorCode::kIoError,
                            removeError.isEmpty() ? QStringLiteral("删除失败") : removeError);
        existed = true;
        // 顺带清理未提交的临时文件与索引/配额记录。
        FileService::removeIfExists(FileService::partPathFor(resolved), nullptr);
        FileService::removeIfExists(FileService::metaPathFor(resolved), nullptr);
        if (m_config.index)
            m_config.index->remove(resolved);
        if (m_config.quota)
            m_config.quota->commit(m_finalRelPath, 0, oldSize);
    }

    Log::info(scope, existed ? QStringLiteral("已删除：%1").arg(m_requestPath)
                             : QStringLiteral("删除幂等（目标不存在）：%1").arg(m_requestPath));
    return sendOk(!existed, false);
}

bool InboundSession::serveRmdir(QString *code, QString *message)
{
    const QString scope = Log::sessionScope(m_id);

    QString resolved;
    QString pathError;
    if (!FileService::resolveRemotePath(m_config.storeDir, m_requestPath, m_config.allowAnyPath,
                                        &resolved, &pathError))
        return failWith(code, message, Protocol::ErrorCode::kBadRequest, pathError);

    const QFileInfo info(resolved);
    // 幂等：目录本就不存在时视为已完成，便于重复执行。
    if (!info.exists()) {
        Log::info(scope, QStringLiteral("删除空目录幂等（目标不存在）：%1").arg(m_requestPath));
        return sendOk(true, false);
    }
    // 只删真实目录：符号链接与非目录拒绝，避免误删链接目标或文件。
    if (info.isSymLink() || !info.isDir())
        return failWith(code, message, Protocol::ErrorCode::kBadRequest,
                        QStringLiteral("只能删除空目录"));

    // 与文件写入互斥：目录路径被占用时不删。
    m_lock = m_locks->tryLock(resolved);
    if (!m_lock.isLocked())
        return failWith(code, message, Protocol::ErrorCode::kBusyFile,
                        QStringLiteral("目标目录正被占用"));

    const QStringList entries = QDir(resolved).entryList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    if (!entries.isEmpty()) {
        // 非空目录保留（skipped）：镜像删除只清理因删除文件而变空的目录。
        Log::info(scope, QStringLiteral("目录非空，保留：%1").arg(m_requestPath));
        return sendOk(true, false);
    }

    if (!QDir().rmdir(resolved))
        return failWith(code, message, Protocol::ErrorCode::kIoError,
                        QStringLiteral("删除空目录失败：%1").arg(m_requestPath));

    Log::info(scope, QStringLiteral("已删除空目录：%1").arg(m_requestPath));
    return sendOk(false, false);
}

void InboundSession::accountCommittedBytes()
{
    if (m_config.quota)
        m_config.quota->commit(m_finalRelPath, m_expectedSize, m_replacedBytes);
}

void InboundSession::throttle(qint64 bytes)
{
    if (m_config.limiter)
        m_config.limiter->acquire(bytes);
    m_taskLimiter.acquire(bytes);
}

bool InboundSession::hashWithBeats(const QString &path, const QString &stage, QString *hash,
                                   QString *error)
{
    m_beatTimer.restart();
    const FileService::ProgressFn progress = [this, stage](qint64 done, qint64 total) {
        if (m_shutdown->loadAcquire() != 0)
            return false;
        return sendBeatIfDue(stage, done, total);
    };

    if (!FileService::computeSha256(path, hash, error, progress)) {
        if (m_shutdown->loadAcquire() != 0 && error)
            *error = QStringLiteral("服务端正在停止，会话中止");
        return false;
    }
    return true;
}

bool InboundSession::sendBeatIfDue(const QString &stage, qint64 done, qint64 total)
{
    if (m_protocolVersion < 2)
        return true;
    if (m_beatTimer.elapsed() < kBeatIntervalMs)
        return true;

    m_beatTimer.restart();
    QString error;
    if (!sendJson(Protocol::beatMessage(m_id, stage, done, total), &error)) {
        Log::debug(Log::sessionScope(m_id), QStringLiteral("发送 beat 失败：%1").arg(error));
        return false;
    }
    return true;
}

bool InboundSession::updateMeta(bool force, QString *error)
{
    if (!m_metaWritten || m_expectedSize <= 0)
        return true;

    const qint64 delta = m_written - m_lastMetaOffset;
    if (!force && delta < kMetaFlushBytes && m_metaTimer.elapsed() < kMetaFlushMs)
        return true;

    if (m_file.isOpen() && !m_file.flush()) {
        if (error)
            *error = QStringLiteral("刷新临时文件失败：%1").arg(m_file.errorString());
        return false;
    }

    FileService::PartMeta meta;
    meta.v = 3;
    meta.size = m_expectedSize;
    meta.sha256 = m_expectedSha;
    meta.chunk = m_config.chunkSize;
    if (m_blockMode) {
        meta.blockSize = m_blocks.blockSize;
        meta.blocks = FileService::encodeBlocks(m_blocks);
        meta.verified = FileService::contiguousBytes(m_blocks);
    } else {
        FileService::BlockMap map = FileService::makeBlockMap(m_expectedSize);
        FileService::markBlocksUpTo(map, m_written);
        meta.blockSize = map.blockSize;
        meta.blocks = FileService::encodeBlocks(map);
        meta.verified = m_written;
    }
    meta.updated = QDateTime::currentDateTimeUtc();
    if (!FileService::writeMeta(m_finalPath, meta, error))
        return false;

    m_lastMetaOffset = m_written;
    m_metaTimer.restart();
    return true;
}

bool InboundSession::waitForData(QString *code, QString *message)
{
    while (m_socket->bytesAvailable() == 0) {
        if (m_shutdown->loadAcquire() != 0)
            return failWith(code, message, Protocol::ErrorCode::kAborted,
                            QStringLiteral("服务端正在停止，会话中止"));

        if (m_socket->state() == QAbstractSocket::UnconnectedState)
            return failWith(code, message, Protocol::ErrorCode::kAborted,
                            QStringLiteral("连接已断开"));

        if (m_idleTimer.elapsed() > static_cast<qint64>(m_config.timeoutSecs) * 1000)
            return failWith(code, message, Protocol::ErrorCode::kTimeout,
                            QStringLiteral("等待数据超时（%1 秒）").arg(m_config.timeoutSecs));

        if (!m_socket->waitForReadyRead(kWaitSliceMs)) {
            const QAbstractSocket::SocketError socketError = m_socket->error();
            if (socketError == QAbstractSocket::SocketTimeoutError)
                continue;
            if (socketError != QAbstractSocket::UnknownSocketError
                || m_socket->state() != QAbstractSocket::ConnectedState)
                return failWith(code, message, Protocol::ErrorCode::kAborted,
                                QStringLiteral("连接已断开"));
        }
    }

    m_idleTimer.restart();
    return true;
}

bool InboundSession::readControlLine(QByteArray *line, QString *code, QString *message)
{
    QJsonObject obj;
    m_hasPendingPayload = false;
    if (!m_transport.readFrame(&obj, &m_pendingPayload, code, message))
        return failWith(code, message, Protocol::ErrorCode::kFrameCorrupt,
                        QStringLiteral("SDK 文件传输帧解码失败"));
    m_hasPendingPayload = !m_pendingPayload.isEmpty();
    *line = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    return true;
}

bool InboundSession::readPayload(qint64 length, QByteArray *payload, QString *code,
                                 QString *message)
{
    throttle(length);
    if (!m_hasPendingPayload || m_pendingPayload.size() != length)
        return failWith(code, message, Protocol::ErrorCode::kFrameCorrupt,
                        QStringLiteral("SDK 帧负载长度不匹配：期望 %1，实际 %2")
                            .arg(length)
                            .arg(m_hasPendingPayload ? m_pendingPayload.size() : 0));
    *payload = std::move(m_pendingPayload);
    m_pendingPayload.clear();
    m_hasPendingPayload = false;
    return true;
}

bool InboundSession::writeBytes(const QByteArray &bytes, QString *error)
{
    qint64 offset = 0;
    while (offset < bytes.size()) {
        const qint64 n = m_socket->write(bytes.constData() + offset, bytes.size() - offset);
        if (n <= 0) {
            if (error)
                *error = QStringLiteral("发送数据失败：%1").arg(m_socket->errorString());
            return false;
        }
        offset += n;

        if (m_socket->bytesToWrite() >= Protocol::kThrottleBytes && !flushSocket(error))
            return false;
    }
    return true;
}

bool InboundSession::sendJson(const QJsonObject &object, QString *error)
{
    Log::debug(Log::sessionScope(m_id),
               QStringLiteral("发送报文：%1").arg(object.value(QStringLiteral("t")).toString()));
    return m_transport.writeFrame(object, {}, error);
}

bool InboundSession::sendDataFrame(const QByteArray &payload, qint64 offset, qint64 seq,
                                   QString *error)
{
    const QJsonObject header =
        Protocol::dataMessage(seq, offset, payload.size(), Protocol::crc32(payload));
    return m_transport.writeFrame(header, payload, error);
}

bool InboundSession::flushSocket(QString *error)
{
    while (m_socket->bytesToWrite() > 0) {
        if (m_shutdown->loadAcquire() != 0) {
            if (error)
                *error = QStringLiteral("服务端正在停止，会话中止");
            return false;
        }
        if (!m_socket->waitForBytesWritten(kWaitSliceMs)) {
            const QAbstractSocket::SocketError socketError = m_socket->error();
            if (socketError == QAbstractSocket::SocketTimeoutError)
                continue;
            if (socketError != QAbstractSocket::UnknownSocketError
                || m_socket->state() != QAbstractSocket::ConnectedState) {
                if (error)
                    *error = QStringLiteral("连接已断开");
                return false;
            }
        }
    }
    return true;
}

bool InboundSession::sendErrorAndClose(const QString &code, const QString &message, bool retryable)
{
    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState)
        return false;

    QString ignored;
    sendJson(Protocol::errorMessage(m_id, code, message, retryable), &ignored);
    flushSocket(&ignored);

    m_socket->disconnectFromHost();
    if (m_socket->state() != QAbstractSocket::UnconnectedState)
        m_socket->waitForDisconnected(500);
    return false;
}

bool InboundSession::sendOk(bool skipped, bool verified)
{
    QString error;
    if (!sendJson(Protocol::okMessage(m_id, m_expectedSize, m_expectedSha, skipped, verified),
                  &error))
        return false;
    return flushSocket(&error);
}

void InboundSession::logFileDone(const QString &status, const QString &code) const
{
    QString sid = m_id;
    const int dash = sid.lastIndexOf(QLatin1Char('-'));
    if (dash >= 0)
        sid = sid.mid(dash + 1);
    if (sid.isEmpty())
        sid = QStringLiteral("unknown");

    // 会话在解析请求前被中断时没有路径；用占位符保证脚本契约里 file= 恒非空。
    const QString file = displayPath().isEmpty() ? QStringLiteral("-") : displayPath();
    const QString opText = m_pushMode ? QStringLiteral("push")
                           : m_deleteMode ? QStringLiteral("delete")
                           : m_rmdirMode ? QStringLiteral("rmdir")
                                         : QStringLiteral("pull");

    QString line = QStringLiteral("[FILE_DONE] sid=%1 op=%2 file=%3 size=%4 status=%5")
                       .arg(sid, opText, file)
                       .arg(m_expectedSize)
                       .arg(status);
    if (!m_expectedSha.isEmpty())
        line += QStringLiteral(" sha256=%1").arg(m_expectedSha);
    if (!code.isEmpty())
        line += QStringLiteral(" code=%1").arg(code);

    QJsonObject fields;
    fields.insert(QStringLiteral("sid"), sid);
    fields.insert(QStringLiteral("op"), opText);
    fields.insert(QStringLiteral("file"), file);
    fields.insert(QStringLiteral("size"), m_expectedSize);
    fields.insert(QStringLiteral("status"), status);
    if (!m_expectedSha.isEmpty())
        fields.insert(QStringLiteral("sha256"), m_expectedSha);
    if (!code.isEmpty())
        fields.insert(QStringLiteral("code"), code);

    Log::event(Log::sessionScope(m_id), QStringLiteral("file_done"), fields, line);
}

void InboundSession::logListDone(const QString &status, const QString &code) const
{
    const QString dir = displayPath().isEmpty() ? QStringLiteral("-") : displayPath();

    QString line = QStringLiteral("[LIST_DONE] sid=%1 op=list dir=%2 files=%3 status=%4")
                       .arg(m_id, dir)
                       .arg(m_listCount)
                       .arg(status);
    if (!code.isEmpty())
        line += QStringLiteral(" code=%1").arg(code);

    QJsonObject fields;
    fields.insert(QStringLiteral("sid"), m_id);
    fields.insert(QStringLiteral("op"), QStringLiteral("list"));
    fields.insert(QStringLiteral("dir"), dir);
    fields.insert(QStringLiteral("files"), m_listCount);
    fields.insert(QStringLiteral("status"), status);
    if (!code.isEmpty())
        fields.insert(QStringLiteral("code"), code);

    Log::event(Log::sessionScope(m_id), QStringLiteral("list_done"), fields, line);
}
