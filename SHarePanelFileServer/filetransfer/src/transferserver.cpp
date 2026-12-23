#include "transferserver.h"

#include "fileservice.h"
#include "protocol.h"
#include "toolog.h"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonObject>
#include <QTimer>
#include <QTcpServer>
#include <QTcpSocket>

namespace {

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

/** 单个连接上的传输会话：解析请求、落盘接收或读取发送 */
class TransferSession : public QObject
{
    Q_OBJECT
public:
    TransferSession(QTcpSocket *socket, const CliOptions &options, TransferServer *server)
        : QObject(socket), m_socket(socket), m_options(options), m_server(server)
    {
        m_idle = new QTimer(this);
        m_idle->setSingleShot(true);
        connect(m_idle, &QTimer::timeout, this, &TransferSession::onIdleTimeout);
        connect(m_socket, &QTcpSocket::readyRead, this, &TransferSession::onReadyRead);
        connect(m_socket, &QTcpSocket::bytesWritten, this, &TransferSession::onBytesWritten);
        connect(m_socket, &QTcpSocket::disconnected, this, &TransferSession::onDisconnected);
        connect(m_socket, &QAbstractSocket::errorOccurred, this,
                [this](QAbstractSocket::SocketError) {
                    Tools::debug(m_options.verbose,
                                 QStringLiteral("套接字异常：%1").arg(m_socket->errorString()));
                });
    }

    void begin()
    {
        const QString line = QStringLiteral("终端接入：%1:%2")
                                 .arg(m_socket->peerAddress().toString())
                                 .arg(m_socket->peerPort());
        Tools::info(line);
        reportEvent(line);
        noteActivity();
    }

private slots:
    void onReadyRead()
    {
        noteActivity();
        m_buffer.append(m_socket->readAll());
        processBuffer();
    }

    void onBytesWritten(qint64)
    {
        noteActivity();
        pumpPull();
    }

    void onIdleTimeout()
    {
        if (m_finished)
            return;
        fail(QStringLiteral("timeout"),
             QStringLiteral("等待数据超时（%1 秒）").arg(m_options.timeoutSecs));
    }

    void onDisconnected()
    {
        m_idle->stop();
        if (m_file.isOpen())
            m_file.close();
        if (!m_finished)
            Tools::debug(m_options.verbose, QStringLiteral("连接已断开（会话未完成）"));
        deleteLater();
    }

private:
    void noteActivity()
    {
        if (m_idle)
            m_idle->start(m_options.timeoutSecs * 1000);
    }

    void processBuffer()
    {
        while (!m_finished) {
            if (m_payloadRemaining > 0) {
                if (m_buffer.isEmpty())
                    break;
                const int take = static_cast<int>(qMin<qint64>(m_payloadRemaining, m_buffer.size()));
                const QByteArray chunk = m_buffer.left(take);
                m_buffer.remove(0, take);
                if (!writeChunk(chunk))
                    return;
                m_payloadRemaining -= take;
                continue;
            }

            const int newline = m_buffer.indexOf('\n');
            if (newline < 0)
                break;
            const QByteArray line = m_buffer.left(newline);
            m_buffer.remove(0, newline + 1);

            bool ok = false;
            const QJsonObject obj = Protocol::decode(line, &ok);
            if (!ok) {
                fail(QStringLiteral("bad_request"), QStringLiteral("报文不是合法 JSON"));
                return;
            }
            if (!handleMessage(obj))
                return;
        }
    }

    bool handleMessage(const QJsonObject &obj)
    {
        const QString type = obj.value(QStringLiteral("t")).toString();
        Tools::debug(m_options.verbose, QStringLiteral("收到报文：%1").arg(type));

        if (type == QLatin1String("req"))
            return handleRequest(obj);
        if (type == QLatin1String("data"))
            return handleData(obj);
        if (type == QLatin1String("done"))
            return handleDone(obj);
        if (type == QLatin1String("cancel")) {
            fail(QStringLiteral("aborted"), QStringLiteral("对方取消传输"));
            return false;
        }
        fail(QStringLiteral("bad_request"), QStringLiteral("未知报文类型：%1").arg(type));
        return false;
    }

    bool handleRequest(const QJsonObject &obj)
    {
        if (!m_id.isEmpty()) {
            fail(QStringLiteral("bad_request"), QStringLiteral("重复的传输请求"));
            return false;
        }
        m_id = obj.value(QStringLiteral("id")).toString();
        if (m_id.isEmpty())
            m_id = Protocol::newId();

        const int version = obj.value(QStringLiteral("v")).toInt(0);
        if (version != Protocol::kVersion) {
            fail(QStringLiteral("unsupported"),
                 QStringLiteral("协议版本不支持：%1").arg(version));
            return false;
        }

        const QString op = obj.value(QStringLiteral("op")).toString();
        const QString requested = obj.value(QStringLiteral("path")).toString();
        QString resolved;
        QString pathError;
        if (!FileService::resolveRemotePath(m_options.storeDir, requested, m_options.allowAnyPath,
                                            &resolved, &pathError)) {
            fail(QStringLiteral("bad_request"), pathError);
            return false;
        }

        if (op == QLatin1String("send"))
            return handlePushRequest(obj, resolved);
        if (op == QLatin1String("pull"))
            return handlePullRequest(obj, resolved);

        fail(QStringLiteral("bad_request"), QStringLiteral("未知操作：%1").arg(op));
        return false;
    }

    bool handlePushRequest(const QJsonObject &obj, const QString &finalPath)
    {
        const qint64 size = static_cast<qint64>(obj.value(QStringLiteral("size")).toDouble(-1));
        const QString sha = obj.value(QStringLiteral("sha256")).toString();
        if (size < 0 || sha.isEmpty()) {
            fail(QStringLiteral("bad_request"), QStringLiteral("推送请求缺少 size 或 sha256"));
            return false;
        }

        // 发起方的 --overwrite 优先，接收方自身的 --overwrite 同样生效
        const bool overwrite = obj.value(QStringLiteral("overwrite")).toBool(false)
                               || m_options.overwrite;

        m_receiveMode = true;
        m_overwrite = overwrite;
        m_expectedSize = size;
        m_expectedSha = sha;
        m_finalPath = finalPath;
        m_partPath = FileService::partPathFor(finalPath);

        if (QFileInfo::exists(finalPath)) {
            if (!overwrite) {
                QString existingHash;
                QString hashError;
                if (FileService::computeSha256(finalPath, &existingHash, &hashError)
                    && existingHash == sha) {
                    reportPolicy(QStringLiteral("跳过"), QStringLiteral("目标已存在且哈希一致"),
                                 QStringLiteral("跳过传输"), finalPath);
                    succeed(true);
                    return false;
                }
                reportPolicy(QStringLiteral("拒绝"),
                             QStringLiteral("目标已存在且未启用 --overwrite"),
                             QStringLiteral("传输被拒绝"), finalPath);
                fail(QStringLiteral("exists"),
                     QStringLiteral("目标文件已存在：%1（如需覆盖请加 --overwrite）")
                         .arg(QFileInfo(finalPath).fileName()));
                return false;
            }
            QString removeError;
            if (!FileService::removeIfExists(finalPath, &removeError)) {
                fail(QStringLiteral("io_error"), removeError);
                return false;
            }
            reportPolicy(QStringLiteral("覆盖"), QStringLiteral("--overwrite 生效"),
                         QStringLiteral("已删除旧文件，重新接收"), finalPath);
        }

        const bool resume = obj.value(QStringLiteral("resume")).toBool(true) && m_options.resume;
        qint64 offset = 0;
        if (resume) {
            const qint64 partSize = FileService::fileSize(m_partPath);
            if (partSize > 0 && partSize == size) {
                QString partHash;
                QString hashError;
                if (FileService::computeSha256(m_partPath, &partHash, &hashError)
                    && partHash == sha) {
                    QString renameError = QStringLiteral("无法完成文件写入");
                    if (FileService::removeIfExists(finalPath, &renameError)
                        && QFile::rename(m_partPath, finalPath)) {
                        reportPolicy(QStringLiteral("跳过"),
                                     QStringLiteral("已有完整临时文件且哈希一致"),
                                     QStringLiteral("直接落盘，跳过传输"), finalPath);
                        succeed(true);
                        return false;
                    }
                }
                FileService::removeIfExists(m_partPath, nullptr);
            } else if (partSize > 0 && partSize < size) {
                offset = partSize;
            } else if (partSize > size) {
                FileService::removeIfExists(m_partPath, nullptr);
            }
        } else {
            FileService::removeIfExists(m_partPath, nullptr);
        }

        QString dirError;
        if (!FileService::ensureParentDir(m_finalPath, &dirError)) {
            fail(QStringLiteral("io_error"), dirError);
            return false;
        }

        m_file.setFileName(m_partPath);
        QIODevice::OpenMode mode = QIODevice::WriteOnly;
        mode |= offset > 0 ? QIODevice::Append : QIODevice::Truncate;
        if (!m_file.open(mode)) {
            fail(QStringLiteral("io_error"),
                 QStringLiteral("无法写入临时文件：%1（%2）")
                     .arg(m_partPath, m_file.errorString()));
            return false;
        }

        m_written = offset;
        m_lastProgressMs = 0;
        send(Protocol::readyMessage(m_id, size, sha, offset));
        const QString startLine = QStringLiteral("开始接收 %1：%2，续传起点=%3")
                                      .arg(QFileInfo(finalPath).fileName(), formatBytes(size))
                                      .arg(offset);
        Tools::info(startLine);
        reportEvent(startLine);
        return true; // 继续处理同一批缓冲区中可能已到达的数据帧
    }

    bool handlePullRequest(const QJsonObject &obj, const QString &finalPath)
    {
        const qint64 size = FileService::fileSize(finalPath);
        if (size < 0) {
            fail(QStringLiteral("not_found"),
                 QStringLiteral("目标文件不存在：%1").arg(obj.value(QStringLiteral("path")).toString()));
            return false;
        }

        QString sha;
        QString hashError;
        if (!FileService::computeSha256(finalPath, &sha, &hashError)) {
            fail(QStringLiteral("io_error"), hashError);
            return false;
        }

        qint64 offset = static_cast<qint64>(obj.value(QStringLiteral("offset")).toDouble(0));
        if (offset < 0 || offset > size)
            offset = 0;

        m_file.setFileName(finalPath);
        if (!m_file.open(QIODevice::ReadOnly)) {
            fail(QStringLiteral("io_error"),
                 QStringLiteral("无法读取文件：%1（%2）").arg(finalPath, m_file.errorString()));
            return false;
        }
        if (!m_file.seek(offset)) {
            fail(QStringLiteral("io_error"), QStringLiteral("无法定位读取位置：%1").arg(offset));
            return false;
        }

        m_pullMode = true;
        m_sendSize = size;
        m_sendOffset = offset;
        m_sendSha = sha;
        m_finalPath = finalPath;

        send(Protocol::readyMessage(m_id, size, sha, offset));
        const QString startLine = QStringLiteral("开始下发 %1：%2，起点=%3")
                                      .arg(QFileInfo(finalPath).fileName(), formatBytes(size))
                                      .arg(offset);
        Tools::info(startLine);
        reportEvent(startLine);
        m_lastProgressMs = 0;
        pumpPull();
        return false;
    }

    bool handleData(const QJsonObject &obj)
    {
        if (!m_receiveMode) {
            fail(QStringLiteral("bad_request"), QStringLiteral("当前状态不接受数据帧"));
            return false;
        }
        const qint64 offset = static_cast<qint64>(obj.value(QStringLiteral("offset")).toDouble(-1));
        const qint64 length = static_cast<qint64>(obj.value(QStringLiteral("len")).toDouble(0));
        if (length <= 0 || length > Protocol::kMaxPayload) {
            fail(QStringLiteral("bad_request"), QStringLiteral("数据帧长度非法：%1").arg(length));
            return false;
        }
        if (offset != m_written) {
            fail(QStringLiteral("range_invalid"),
                 QStringLiteral("数据偏移不连续：期望 %1，收到 %2").arg(m_written).arg(offset));
            return false;
        }
        m_payloadRemaining = length;
        return true;
    }

    bool handleDone(const QJsonObject &)
    {
        if (!m_receiveMode) {
            fail(QStringLiteral("bad_request"), QStringLiteral("当前状态不接受 done 报文"));
            return false;
        }
        m_file.close();

        QString hash;
        QString hashError;
        if (!FileService::computeSha256(m_partPath, &hash, &hashError)) {
            fail(QStringLiteral("io_error"), hashError);
            return false;
        }
        if (m_written != m_expectedSize || hash != m_expectedSha) {
            fail(QStringLiteral("hash_mismatch"),
                 QStringLiteral("完整性校验失败：已收 %1 字节，哈希不一致（保留 .part 供续传）")
                     .arg(m_written));
            return false;
        }

        const QString verifyLine = QStringLiteral("完整性校验通过（SHA-256 一致）：%1")
                                       .arg(QFileInfo(m_finalPath).fileName());
        Tools::info(verifyLine);
        reportEvent(verifyLine);

        QString removeError;
        if (m_overwrite && !FileService::removeIfExists(m_finalPath, &removeError)) {
            fail(QStringLiteral("io_error"), removeError);
            return false;
        }
        if (!QFile::rename(m_partPath, m_finalPath)) {
            fail(QStringLiteral("io_error"),
                 QStringLiteral("无法将临时文件重命名为目标文件：%1")
                     .arg(QFileInfo(m_finalPath).fileName()));
            return false;
        }

        succeed(false);
        return false;
    }

    bool writeChunk(const QByteArray &chunk)
    {
        if (!m_file.isOpen()) {
            fail(QStringLiteral("io_error"), QStringLiteral("临时文件未打开"));
            return false;
        }
        const qint64 written = m_file.write(chunk);
        if (written != chunk.size()) {
            fail(QStringLiteral("io_error"),
                 QStringLiteral("写入失败：%1（%2）").arg(m_partPath, m_file.errorString()));
            return false;
        }
        m_written += written;
        if (m_written > m_expectedSize) {
            fail(QStringLiteral("bad_request"), QStringLiteral("接收数据超出声明大小"));
            return false;
        }
        reportProgress(false);
        return true;
    }

    void pumpPull()
    {
        if (!m_pullMode || m_finished)
            return;

        while (m_socket->bytesToWrite() < Protocol::kThrottleBytes) {
            const qint64 remaining = m_sendSize - m_sendOffset;
            if (remaining <= 0) {
                // 所有 data 帧都 write 到 socket 了，但 TCP 发送缓冲区还没排空；
                // 延迟到 bytesWritten 再次回调时再 succeed，避免 Client 还没读到 data 就被关连接。
                if (m_socket->bytesToWrite() == 0) {
                    m_file.close();
                    succeed(false);
                }
                return;
            }
            const qint64 length = qMin<qint64>(m_options.chunkSize, remaining);
            const QByteArray data = m_file.read(length);
            if (data.size() != length) {
                fail(QStringLiteral("io_error"), QStringLiteral("读取源文件失败：%1").arg(m_file.errorString()));
                return;
            }
            m_socket->write(Protocol::encode(Protocol::dataMessage(++m_seq, m_sendOffset, length)));
            m_socket->write(data);
            m_sendOffset += length;
            reportProgress(false);
        }
    }

    void send(const QJsonObject &obj)
    {
        Tools::debug(m_options.verbose,
                     QStringLiteral("发送报文：%1").arg(obj.value(QStringLiteral("t")).toString()));
        m_socket->write(Protocol::encode(obj));
    }

    void succeed(bool skipped)
    {
        if (m_finished)
            return;
        m_finished = true;
        m_idle->stop();
        if (m_file.isOpen())
            m_file.close();
        send(Protocol::okMessage(m_id, m_expectedSize > 0 ? m_expectedSize : m_sendSize,
                                 m_expectedSha.isEmpty() ? m_sendSha : m_expectedSha, skipped));
        const QString name = m_finalPath.isEmpty() ? m_partPath : m_finalPath;
        QString doneLine;
        QString status;
        QString checksum;
        if (skipped) {
            status = QStringLiteral("跳过");
            checksum = QStringLiteral("一致");
            doneLine = QStringLiteral("会话结束（跳过）：%1").arg(QFileInfo(name).fileName());
        } else if (m_pullMode) {
            status = QStringLiteral("成功");
            checksum = QStringLiteral("未校验");
            reportProgress(true);
            doneLine = QStringLiteral("下发完成：%1（%2）")
                           .arg(QFileInfo(name).fileName(), formatBytes(m_sendSize));
        } else {
            status = QStringLiteral("成功");
            checksum = QStringLiteral("一致");
            reportProgress(true);
            doneLine = QStringLiteral("接收完成：%1（%2）")
                           .arg(QFileInfo(name).fileName(), formatBytes(m_expectedSize));
        }
        Tools::info(doneLine);
        reportEvent(doneLine);
        reportFileDone(status, checksum);
        m_socket->disconnectFromHost();
    }

    void fail(const QString &code, const QString &message)
    {
        if (m_finished)
            return;
        m_finished = true;
        m_idle->stop();
        if (m_file.isOpen())
            m_file.close();
        Tools::error(QStringLiteral("[%1] %2").arg(code, message));
        reportEvent(QStringLiteral("错误 [%1] %2").arg(code, message));
        if ((m_receiveMode || m_pullMode) && !m_finalPath.isEmpty()) {
            reportFileDone(QStringLiteral("失败"),
                           code == QLatin1String("hash_mismatch")
                               ? QStringLiteral("不一致")
                               : QStringLiteral("未校验"),
                           code);
        }
        send(Protocol::errorMessage(m_id, code, message));
        m_socket->disconnectFromHost();
    }

    /** 关键节点事件：仅转发给 UI/订阅方（控制台行已由调用处输出） */
    void reportEvent(const QString &text)
    {
        if (m_server)
            m_server->notifySessionEvent(text);
    }

    /** 同名文件处理策略与结果：接收端必须可见（覆盖/跳过/拒绝） */
    void reportPolicy(const QString &policy, const QString &reason, const QString &result,
                      const QString &path)
    {
        const QString line = QStringLiteral("同名文件处理：策略=%1，原因=%2，结果=%3：%4")
                                 .arg(policy, reason, result, QFileInfo(path).fileName());
        Tools::info(line);
        reportEvent(line);
    }

    /** 进度日志 + sessionProgress 信号；250ms 节流，传完最后一个字节必报（100% 仅一次） */
    void reportProgress(bool force)
    {
        const qint64 total = m_receiveMode ? m_expectedSize : m_sendSize;
        const qint64 done = m_receiveMode ? m_written : m_sendOffset;
        if (total <= 0 || (!m_receiveMode && !m_pullMode))
            return;
        const bool finishedAll = done >= total;
        if (finishedAll && m_finalProgressReported)
            return;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (!force && !finishedAll && now - m_lastProgressMs < 250)
            return;
        m_lastProgressMs = now;
        if (finishedAll)
            m_finalProgressReported = true;

        const QString name = QFileInfo(m_finalPath).fileName();
        const QString direction = m_receiveMode ? QStringLiteral("接收") : QStringLiteral("下发");
        const double percent = done * 100.0 / total;
        const QString line = QStringLiteral("[PROGRESS] %1 %2: %3% (%4 / %5 字节)")
                                 .arg(direction, name)
                                 .arg(percent, 0, 'f', 1)
                                 .arg(done)
                                 .arg(total);
        Tools::info(line);
        if (m_server)
            m_server->notifySessionProgress(name, done, total);
    }

    /** 单文件完成日志 + fileCompleted 信号：file/size/status/sha256 四要素齐全 */
    void reportFileDone(const QString &status, const QString &checksum,
                        const QString &reason = QString())
    {
        const QString name = QFileInfo(m_finalPath.isEmpty() ? m_partPath : m_finalPath).fileName();
        if (name.isEmpty())
            return;
        const qint64 size = m_receiveMode ? m_expectedSize : m_sendSize;
        QString line = QStringLiteral("[FILE_DONE] file=%1 size=%2 status=%3 sha256=%4")
                           .arg(name)
                           .arg(size)
                           .arg(status, checksum);
        if (!reason.isEmpty())
            line += QStringLiteral(" reason=%1").arg(reason);
        Tools::info(line);
        if (m_server) {
            m_server->notifyFileCompleted(name, size, status, checksum);
            m_server->notifySessionEvent(line);
        }
    }

private:
    QTcpSocket *m_socket = nullptr;
    const CliOptions m_options;
    TransferServer *m_server = nullptr;
    QTimer *m_idle = nullptr;
    qint64 m_lastProgressMs = 0;
    bool m_finalProgressReported = false;

    QByteArray m_buffer;
    QFile m_file;

    QString m_id;
    bool m_finished = false;
    qint64 m_payloadRemaining = 0;

    bool m_receiveMode = false;
    bool m_overwrite = false;
    qint64 m_written = 0;
    qint64 m_expectedSize = 0;
    QString m_expectedSha;
    QString m_finalPath;
    QString m_partPath;

    bool m_pullMode = false;
    qint64 m_sendSize = 0;
    qint64 m_sendOffset = 0;
    QString m_sendSha;
    qint64 m_seq = 0;
};

} // namespace

TransferServer::TransferServer(const CliOptions &options, QObject *parent)
    : QObject(parent), m_options(options)
{
}

bool TransferServer::start(QString *error)
{
    if (!m_options.listenEnabled)
        return true;

    m_server = new QTcpServer(this);
    connect(m_server, &QTcpServer::newConnection, this, &TransferServer::onNewConnection);

    QHostAddress address;
    if (!address.setAddress(m_options.listenAddress)) {
        if (error)
            *error = QStringLiteral("监听地址非法：%1").arg(m_options.listenAddress);
        return false;
    }
    if (!m_server->listen(address, m_options.listenPort)) {
        if (error) {
            *error = QStringLiteral("监听端口 %1 失败：%2（请更换 --listen-port）")
                         .arg(m_options.listenPort)
                         .arg(m_server->errorString());
        }
        return false;
    }
    return true;
}

bool TransferServer::isListening() const
{
    return m_server && m_server->isListening();
}

quint16 TransferServer::listeningPort() const
{
    return m_server && m_server->isListening() ? m_server->serverPort() : 0;
}

void TransferServer::stop()
{
    if (!m_server)
        return;
    m_server->close();
}

void TransferServer::onNewConnection()
{
    while (m_server->hasPendingConnections()) {
        QTcpSocket *socket = m_server->nextPendingConnection();
        auto *session = new TransferSession(socket, m_options, this);
        session->begin();
    }
}

void TransferServer::notifySessionProgress(const QString &fileName, qint64 transferred,
                                           qint64 total)
{
    emit sessionProgress(fileName, transferred, total);
}

void TransferServer::notifyFileCompleted(const QString &fileName, qint64 size,
                                         const QString &status, const QString &checksum)
{
    emit fileCompleted(fileName, size, status, checksum);
}

void TransferServer::notifySessionEvent(const QString &text)
{
    emit sessionEvent(text);
}

#include "transferserver.moc"
