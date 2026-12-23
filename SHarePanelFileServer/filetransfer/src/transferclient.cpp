#include "transferclient.h"

#include "fileservice.h"
#include "protocol.h"
#include "toolog.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonObject>
#include <QTcpSocket>
#include <QTimer>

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

int exitCodeForError(const QString &code)
{
    if (code == QLatin1String("hash_mismatch"))
        return 5;
    if (code == QLatin1String("timeout"))
        return 6;
    if (code == QLatin1String("aborted"))
        return 7;
    return 3;
}

} // namespace

TransferClient::TransferClient(const CliOptions &options, QObject *parent)
    : QObject(parent), m_options(options)
{
    m_socket = new QTcpSocket(this);
    m_idle = new QTimer(this);
    m_idle->setSingleShot(true);

    connect(m_socket, &QTcpSocket::connected, this, &TransferClient::onConnected);
    connect(m_socket, &QTcpSocket::readyRead, this, &TransferClient::onReadyRead);
    connect(m_socket, &QTcpSocket::bytesWritten, this, &TransferClient::onBytesWritten);
    connect(m_socket, &QTcpSocket::disconnected, this, &TransferClient::onDisconnected);
    connect(m_idle, &QTimer::timeout, this, &TransferClient::onIdleTimeout);

    connect(m_socket, &QAbstractSocket::errorOccurred, this,
            [this](QAbstractSocket::SocketError) {
                if (m_finished)
                    return;
                if (m_state == State::Connecting) {
                    fail(2, QStringLiteral("连接目标失败：%1").arg(m_socket->errorString()));
                    return;
                }
                fail(7, QStringLiteral("网络异常：%1").arg(m_socket->errorString()));
            });
}

void TransferClient::noteActivity()
{
    if (m_idle)
        m_idle->start(m_options.timeoutSecs * 1000);
}

void TransferClient::start()
{
    m_isSend = m_options.op == CliOptions::Op::Send;
    m_id = Protocol::newId();

    if (m_isSend) {
        const QFileInfo sourceInfo(m_options.sourcePath);
        if (!sourceInfo.exists() || !sourceInfo.isFile()) {
            fail(4, QStringLiteral("源文件不存在：%1").arg(m_options.sourcePath));
            return;
        }
        m_size = sourceInfo.size();
        QString hashError;
        if (!FileService::computeSha256(m_options.sourcePath, &m_sendSha, &hashError)) {
            fail(4, QStringLiteral("计算源文件校验值失败：%1").arg(hashError));
            return;
        }
        m_destPath = m_options.destPath.isEmpty() ? sourceInfo.fileName() : m_options.destPath;
        Tools::info(QStringLiteral("待发送：%1（%2）").arg(sourceInfo.fileName(), formatBytes(m_size)));
    } else {
        const QString name = m_options.destPath.isEmpty() ? QFileInfo(m_options.remotePath).fileName()
                                                          : m_options.destPath;
        m_destPath = QFileInfo(name).absoluteFilePath();
        m_partPath = FileService::partPathFor(m_destPath);

        if (QFileInfo::exists(m_destPath) && !m_options.overwrite) {
            fail(3, QStringLiteral("本地目标已存在：%1（如需覆盖请加 --overwrite）")
                       .arg(QFileInfo(m_destPath).fileName()));
            return;
        }
        if (m_options.resume) {
            const qint64 partSize = FileService::fileSize(m_partPath);
            if (partSize > 0)
                m_requestedOffset = partSize;
        }
    }

    m_state = State::Connecting;
    noteActivity();
    Tools::info(QStringLiteral("正在连接 %1:%2 ...")
                    .arg(m_options.host)
                    .arg(m_options.targetPort));
    m_socket->connectToHost(m_options.host, m_options.targetPort);
}

void TransferClient::onConnected()
{
    noteActivity();
    m_state = State::WaitReady;

    if (m_isSend) {
        m_socket->write(Protocol::encode(Protocol::requestMessage(
            m_id, QStringLiteral("send"), m_destPath, m_size, m_sendSha, 0, m_options.resume,
            m_options.overwrite)));
    } else {
        m_socket->write(Protocol::encode(Protocol::requestMessage(
            m_id, QStringLiteral("pull"), m_options.remotePath, 0, QString(), m_requestedOffset,
            m_options.resume, m_options.overwrite)));
    }
}

void TransferClient::onReadyRead()
{
    noteActivity();
    m_buffer.append(m_socket->readAll());
    processBuffer();
}

void TransferClient::onBytesWritten(qint64)
{
    noteActivity();
    pumpSend();
}

void TransferClient::onDisconnected()
{
    if (m_finished)
        return;
    if (m_state == State::Connecting || m_state == State::WaitReady)
        fail(7, QStringLiteral("连接被对端关闭"));
    else
        fail(7, QStringLiteral("传输中连接中断"));
}

void TransferClient::onIdleTimeout()
{
    if (m_finished)
        return;
    if (m_state == State::Connecting)
        fail(2, QStringLiteral("连接超时（%1 秒）").arg(m_options.timeoutSecs));
    else
        fail(6, QStringLiteral("操作超时（%1 秒无数据交互）").arg(m_options.timeoutSecs));
}

void TransferClient::processBuffer()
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
            fail(3, QStringLiteral("服务端返回非法报文"));
            return;
        }
        if (!handleMessage(obj))
            return;
    }
}

bool TransferClient::handleMessage(const QJsonObject &obj)
{
    const QString type = obj.value(QStringLiteral("t")).toString();
    Tools::debug(m_options.verbose, QStringLiteral("收到报文：%1").arg(type));

    if (type == QLatin1String("ready")) {
        handleReady(obj);
        return false;
    }
    if (type == QLatin1String("data")) {
        handleData(obj);
        return true;
    }
    if (type == QLatin1String("ok")) {
        handleOk(obj);
        return false;
    }
    if (type == QLatin1String("error")) {
        handleError(obj);
        return false;
    }
    fail(3, QStringLiteral("未知报文类型：%1").arg(type));
    return false;
}

void TransferClient::handleReady(const QJsonObject &obj)
{
    const qint64 size = static_cast<qint64>(obj.value(QStringLiteral("size")).toDouble(-1));
    const qint64 offset = static_cast<qint64>(obj.value(QStringLiteral("offset")).toDouble(0));
    const QString sha = obj.value(QStringLiteral("sha256")).toString();

    if (m_isSend) {
        if (offset < 0 || offset > m_size) {
            fail(3, QStringLiteral("服务端返回的续传偏移非法：%1").arg(offset));
            return;
        }
        m_file.setFileName(m_options.sourcePath);
        if (!m_file.open(QIODevice::ReadOnly) || !m_file.seek(offset)) {
            fail(4, QStringLiteral("无法读取源文件：%1").arg(m_file.errorString()));
            return;
        }
        m_written = offset;
        m_startBytes = offset;
        if (offset > 0)
            Tools::info(QStringLiteral("断点续传：从 %1 继续发送").arg(formatBytes(offset)));
        m_state = State::Sending;
        m_started.start();
        m_lastProgressMs = 0;
        pumpSend();
        return;
    }

    if (size < 0) {
        fail(3, QStringLiteral("服务端未返回文件大小"));
        return;
    }
    m_size = size;
    m_receiveSha = sha;
    m_written = offset;

    if (offset > 0) {
        const qint64 partSize = FileService::fileSize(m_partPath);
        if (partSize != offset) {
            fail(7, QStringLiteral("本地续传状态已变化（part=%1，请求续传点=%2），请重试")
                       .arg(partSize)
                       .arg(offset));
            return;
        }
        m_file.setFileName(m_partPath);
        if (!m_file.open(QIODevice::WriteOnly | QIODevice::Append)) {
            fail(4, QStringLiteral("无法打开临时文件：%1").arg(m_file.errorString()));
            return;
        }
        Tools::info(QStringLiteral("断点续传：从 %1 继续接收").arg(formatBytes(offset)));
    } else {
        QString dirError;
        if (!FileService::ensureParentDir(m_destPath, &dirError)) {
            fail(4, dirError);
            return;
        }
        m_file.setFileName(m_partPath);
        if (!m_file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            fail(4, QStringLiteral("无法创建临时文件：%1").arg(m_file.errorString()));
            return;
        }
        FileService::removeIfExists(m_partPath + QStringLiteral(".stale"), nullptr);
    }

    m_startBytes = offset;
    m_state = State::Receiving;
    m_started.start();
    m_lastProgressMs = 0;
    Tools::info(QStringLiteral("远端就绪：%1，续传起点=%2")
                    .arg(formatBytes(m_size))
                    .arg(offset));
}

void TransferClient::handleData(const QJsonObject &obj)
{
    if (m_state != State::Receiving) {
        fail(3, QStringLiteral("当前状态不接受数据帧"));
        return;
    }
    const qint64 offset = static_cast<qint64>(obj.value(QStringLiteral("offset")).toDouble(-1));
    const qint64 length = static_cast<qint64>(obj.value(QStringLiteral("len")).toDouble(0));
    if (length <= 0 || length > Protocol::kMaxPayload) {
        fail(3, QStringLiteral("数据帧长度非法：%1").arg(length));
        return;
    }
    if (offset != m_written) {
        fail(3, QStringLiteral("数据偏移不连续：期望 %1，收到 %2").arg(m_written).arg(offset));
        return;
    }
    m_payloadRemaining = length;
}

bool TransferClient::writeChunk(const QByteArray &chunk)
{
    if (!m_file.isOpen()) {
        fail(4, QStringLiteral("临时文件未打开"));
        return false;
    }
    const qint64 written = m_file.write(chunk);
    if (written != chunk.size()) {
        fail(4, QStringLiteral("写入临时文件失败：%1").arg(m_file.errorString()));
        return false;
    }
    m_written += written;
    updateProgress();
    return true;
}

void TransferClient::handleOk(const QJsonObject &obj)
{
    if (m_isSend) {
        const bool skipped = obj.value(QStringLiteral("skipped")).toBool(false);
        if (skipped)
            succeed(QStringLiteral("目标已存在且哈希一致，已跳过传输"));
        else
            succeed(QStringLiteral("发送完成：%1（%2，SHA-256 校验通过）")
                        .arg(QFileInfo(m_options.sourcePath).fileName(), formatBytes(m_size)));
        return;
    }

    m_file.close();
    QString hash;
    QString hashError;
    if (!FileService::computeSha256(m_partPath, &hash, &hashError)) {
        fail(5, QStringLiteral("校验本地文件失败：%1").arg(hashError));
        return;
    }
    if (!m_receiveSha.isEmpty() && hash != m_receiveSha) {
        fail(5, QStringLiteral("完整性校验失败，已保留临时文件：%1")
                   .arg(QFileInfo(m_partPath).fileName()));
        return;
    }

    QString removeError;
    if (m_options.overwrite && !FileService::removeIfExists(m_destPath, &removeError)) {
        fail(4, removeError);
        return;
    }
    if (!QFile::rename(m_partPath, m_destPath)) {
        fail(4, QStringLiteral("无法重命名临时文件为目标文件：%1")
                   .arg(QFileInfo(m_destPath).fileName()));
        return;
    }
    succeed(QStringLiteral("拉取完成：%1（%2，SHA-256 校验通过）")
                .arg(QFileInfo(m_destPath).fileName(), formatBytes(m_size)));
}

void TransferClient::handleError(const QJsonObject &obj)
{
    const QString code = obj.value(QStringLiteral("code")).toString();
    const QString message = obj.value(QStringLiteral("msg")).toString();
    fail(exitCodeForError(code), QStringLiteral("[%1] %2").arg(code, message));
}

void TransferClient::pumpSend()
{
    if (m_state != State::Sending || m_finished)
        return;

    while (m_socket->bytesToWrite() < Protocol::kThrottleBytes) {
        const qint64 remaining = m_size - m_written;
        if (remaining <= 0) {
            if (m_socket->bytesToWrite() == 0) {
                m_socket->write(Protocol::encode(Protocol::doneMessage(m_id, m_sendSha)));
                m_state = State::WaitFinal;
                updateProgress(true);
            }
            return;
        }
        const qint64 length = qMin<qint64>(m_options.chunkSize, remaining);
        const QByteArray data = m_file.read(length);
        if (data.size() != length) {
            fail(4, QStringLiteral("读取源文件失败：%1").arg(m_file.errorString()));
            return;
        }
        m_socket->write(Protocol::encode(Protocol::dataMessage(++m_sendSeq, m_written, length)));
        m_socket->write(data);
        m_written += length;
        updateProgress();
    }
}

void TransferClient::updateProgress(bool force)
{
    if (m_size <= 0)
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!force && now - m_lastProgressMs < 250)
        return;
    m_lastProgressMs = now;

    const qint64 elapsedMs = m_started.isValid() ? m_started.elapsed() : 0;
    const double seconds = elapsedMs > 0 ? elapsedMs / 1000.0 : 0.0;
    const double rate = seconds > 0 ? (m_written - m_startBytes) / seconds : 0.0;
    const int percent = static_cast<int>(qMin<qint64>(100, m_size > 0 ? (m_written * 100) / m_size : 0));

    Tools::progress(QStringLiteral("进度 %1%  %2/s  %3/%4")
                        .arg(percent, 3)
                        .arg(formatBytes(static_cast<qint64>(rate)), 12)
                        .arg(formatBytes(m_written), 9)
                        .arg(formatBytes(m_size)));
    m_progressShown = true;
    emit progress(m_written, m_size, rate);
}

void TransferClient::abortTransfer()
{
    if (m_finished)
        return;
    m_finished = true;
    m_state = State::Idle;
    if (m_idle)
        m_idle->stop();
    if (m_file.isOpen())
        m_file.close();
    if (m_progressShown) {
        Tools::progressEnd();
        m_progressShown = false;
    }
    if (m_socket) {
        if (m_socket->state() == QAbstractSocket::ConnectedState)
            m_socket->disconnectFromHost();
        else
            m_socket->abort();
    }
    emit finished(7, QStringLiteral("传输已中止"));
}

bool TransferClient::isFinished() const
{
    return m_finished;
}

void TransferClient::fail(int exitCode, const QString &summary)
{
    if (m_finished)
        return;
    m_finished = true;
    m_state = State::Idle;
    m_idle->stop();
    if (m_file.isOpen())
        m_file.close();
    if (m_progressShown)
        Tools::progressEnd();
    Tools::error(summary);
    m_socket->disconnectFromHost();
    emit finished(exitCode, summary);
}

void TransferClient::succeed(const QString &summary)
{
    if (m_finished)
        return;
    m_finished = true;
    m_state = State::Idle;
    m_idle->stop();
    if (m_file.isOpen())
        m_file.close();
    if (m_progressShown) {
        if (m_written == m_size)
            updateProgress(true);
        Tools::progressEnd();
    }
    Tools::info(summary);
    m_socket->disconnectFromHost();
    emit finished(0, summary);
}
