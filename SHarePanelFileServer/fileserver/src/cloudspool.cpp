#include "cloudspool.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QTcpSocket>
#include <QThread>

#include <memory>

#include "cloudprotocol.h"
#include "fileservice.h"
#include "log.h"
#include "protocol.h"

namespace {

constexpr qint64 kDefaultBlockSize = 4 * 1024 * 1024;

/** 取响应头里的 Content-Length；-1 表示未给出 */
qint64 contentLengthOf(const QByteArray &head)
{
    const QList<QByteArray> lines = head.split('\n');
    for (int i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        if (line.toLower().startsWith("content-length:"))
            return line.mid(15).trimmed().toLongLong();
    }
    return -1;
}

QString digestOf(const QByteArray &sha256)
{
    return QString::fromLatin1(sha256.toHex());
}

} // namespace

CloudSpool::CloudSpool(const Options &options)
    : m_options(options)
{
    QString error;
    if (!CloudTransport::parseUrl(options.url, 9701, &m_tls, &m_host, &m_port, &error)) {
        Log::error(Log::listenerScope(),
                   QStringLiteral("暂存服务地址非法：%1").arg(error));
        return;
    }
    m_valid = !options.sn.isEmpty() && !options.token.isEmpty();
}

QString CloudSpool::hostHeader() const
{
    return QStringLiteral("%1:%2").arg(m_host).arg(static_cast<int>(m_port));
}

QString CloudSpool::authorization(const QString &method, const QString &path, qint64 tsMs) const
{
    const QString input = QStringLiteral("fsrest1:%1:%2:%3:%4")
                              .arg(m_options.sn, method.toUpper(), path)
                              .arg(tsMs);
    const QString mac = Protocol::hmacSha256Hex(m_options.token.toUtf8(), input.toUtf8());
    return QStringLiteral("FSSN sn=%1, ts=%2, mac=%3")
        .arg(m_options.sn)
        .arg(tsMs)
        .arg(mac);
}

CloudSpool::RawReply CloudSpool::call(const QString &method, const QString &target,
                                      const QByteArray &body, const QString &contentType)
{
    RawReply reply;
    std::unique_ptr<QTcpSocket> socket;

    if (m_tls) {
        auto *ssl = new QSslSocket;
        QSslConfiguration config = QSslConfiguration::defaultConfiguration();
        // 证书钉扎时先放开链校验，握手后按指纹做强校验（等价于只信任该证书）。
        if (m_options.insecure || !m_options.pin.isEmpty())
            ssl->setPeerVerifyMode(QSslSocket::VerifyNone);
        if (!m_options.caFile.isEmpty()) {
            const QList<QSslCertificate> extra = QSslCertificate::fromPath(m_options.caFile);
            if (!extra.isEmpty()) {
                QList<QSslCertificate> list = config.caCertificates();
                list.append(extra);
                config.setCaCertificates(list);
            }
        }
        ssl->setSslConfiguration(config);
        ssl->connectToHostEncrypted(m_host, m_port);
        if (!ssl->waitForEncrypted(m_options.timeoutMs)) {
            reply.error = QStringLiteral("TLS 建连失败：%1").arg(ssl->errorString());
            ssl->abort();
            delete ssl;
            return reply;
        }
        if (!m_options.pin.isEmpty()) {
            QString expected = m_options.pin;
            expected.remove(QLatin1Char(':'));
            const QString actual = digestOf(
                ssl->peerCertificate().digest(QCryptographicHash::Sha256));
            if (actual.compare(expected, Qt::CaseInsensitive) != 0) {
                reply.error = QStringLiteral("证书指纹不匹配：期望 %1，实际 %2")
                                  .arg(expected, actual);
                ssl->abort();
                delete ssl;
                return reply;
            }
        }
        socket.reset(ssl);
    } else {
        auto *plain = new QTcpSocket;
        plain->connectToHost(m_host, m_port);
        if (!plain->waitForConnected(m_options.timeoutMs)) {
            reply.error = QStringLiteral("连接暂存服务失败：%1").arg(plain->errorString());
            delete plain;
            return reply;
        }
        socket.reset(plain);
    }

    const QString path = target.split(QLatin1Char('?')).first();
    const qint64 ts = QDateTime::currentMSecsSinceEpoch();
    QByteArray request;
    request += method.toUtf8() + ' ' + target.toUtf8() + " HTTP/1.1\r\n";
    request += "Host: " + hostHeader().toUtf8() + "\r\n";
    request += "Authorization: " + authorization(method, path, ts).toUtf8() + "\r\n";
    if (!contentType.isEmpty())
        request += "Content-Type: " + contentType.toUtf8() + "\r\n";
    request += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    request += "Connection: close\r\n\r\n";
    request += body;

    if (socket->write(request) < 0 || !socket->waitForBytesWritten(m_options.timeoutMs)) {
        reply.error = QStringLiteral("发送请求失败：%1").arg(socket->errorString());
        return reply;
    }

    QByteArray rx;
    for (;;) {
        const int headerEnd = rx.indexOf("\r\n\r\n");
        if (headerEnd >= 0) {
            const qint64 length = contentLengthOf(rx.left(headerEnd));
            if (length >= 0 && rx.size() - headerEnd - 4 >= length)
                break;
        }
        if (socket->bytesAvailable() == 0 && !socket->waitForReadyRead(m_options.timeoutMs)) {
            if (socket->bytesAvailable() > 0)
                continue;
            break;
        }
        rx += socket->readAll();
    }

    const int headerEnd = rx.indexOf("\r\n\r\n");
    if (headerEnd < 0) {
        reply.error = QStringLiteral("响应不完整（%1 字节）").arg(rx.size());
        return reply;
    }
    const QList<QByteArray> lines = rx.left(headerEnd).split('\n');
    const QList<QByteArray> statusParts = lines.value(0).trimmed().split(' ');
    if (statusParts.size() < 2) {
        reply.error = QStringLiteral("状态行非法：%1")
                          .arg(QString::fromLatin1(lines.value(0).trimmed()));
        return reply;
    }
    reply.status = statusParts.at(1).toInt();
    const qint64 length = contentLengthOf(rx.left(headerEnd));
    QByteArray payload = rx.mid(headerEnd + 4);
    if (length >= 0 && payload.size() > length)
        payload.truncate(static_cast<int>(length));
    reply.body = payload;
    return reply;
}

CloudSpool::RawReply CloudSpool::withRetry(const QString &method, const QString &target,
                                           const QByteArray &body, const QString &contentType)
{
    RawReply reply;
    const int attempts = qMax(0, m_options.retries) + 1;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        reply = call(method, target, body, contentType);
        if (reply.status != 0)
            return reply;
        Log::warn(Log::listenerScope(),
                  QStringLiteral("暂存请求失败（第 %1/%2 次）：%3 %4：%5")
                      .arg(attempt + 1)
                      .arg(attempts)
                      .arg(method, target, reply.error));
        if (attempt + 1 < attempts)
            QThread::msleep(static_cast<unsigned long>(200 * (attempt + 1)));
    }
    return reply;
}

bool CloudSpool::parseReply(const RawReply &reply, const QString &action, QJsonObject *object,
                            QString *error) const
{
    if (reply.status == 0) {
        if (error)
            *error = QStringLiteral("%1失败：%2").arg(action, reply.error);
        return false;
    }
    QJsonObject parsed;
    if (!reply.body.isEmpty()) {
        const QJsonDocument document = QJsonDocument::fromJson(reply.body);
        if (document.isObject())
            parsed = document.object();
    }
    if (reply.status < 200 || reply.status >= 300) {
        if (error) {
            const QString code = parsed.value(QStringLiteral("code")).toString();
            const QString message = parsed.value(QStringLiteral("message")).toString();
            *error = QStringLiteral("%1失败：HTTP %2 %3 %4")
                         .arg(action)
                         .arg(reply.status)
                         .arg(code, message)
                         .trimmed();
        }
        return false;
    }
    if (object)
        *object = parsed;
    return true;
}

bool CloudSpool::uploadFile(const QString &localPath, const QString &targetSn,
                            const QString &remotePath, QString *objectId, QString *error)
{
    QFile file(localPath);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("打开本地文件失败：%1").arg(file.errorString());
        return false;
    }
    const qint64 size = file.size();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    {
        char buffer[1 << 16];
        qint64 left = size;
        while (left > 0) {
            const qint64 want = qMin<qint64>(left, sizeof(buffer));
            const qint64 got = file.read(buffer, want);
            if (got <= 0) {
                if (error)
                    *error = QStringLiteral("读取本地文件失败：%1").arg(file.errorString());
                return false;
            }
            hash.addData(buffer, static_cast<int>(got));
            left -= got;
        }
    }
    const QString sha256 = digestOf(hash.result());
    const qint64 blockSize = m_options.blockSize > 0 ? m_options.blockSize
                                                     : FileService::blockSizeFor(size);

    QJsonObject create;
    create.insert(QStringLiteral("target"), targetSn);
    create.insert(QStringLiteral("path"), remotePath);
    create.insert(QStringLiteral("size"), static_cast<double>(size));
    create.insert(QStringLiteral("sha256"), sha256);
    create.insert(QStringLiteral("blockSize"), static_cast<double>(blockSize));

    const RawReply created = withRetry(QStringLiteral("POST"), QStringLiteral("/v1/spool/uploads"),
                                       QJsonDocument(create).toJson(QJsonDocument::Compact),
                                       QStringLiteral("application/json"));
    QJsonObject reply;
    if (!parseReply(created, QStringLiteral("申请暂存上传"), &reply, error))
        return false;

    const QString id = reply.value(QStringLiteral("objectId")).toString();
    if (id.isEmpty()) {
        if (error)
            *error = QStringLiteral("云端未返回 objectId");
        return false;
    }
    const qint64 effectiveBlock = static_cast<qint64>(
        reply.value(QStringLiteral("blockSize")).toDouble(static_cast<double>(blockSize)));
    const QString bitmap = reply.value(QStringLiteral("blocks")).toString();
    const qint64 blockCount = effectiveBlock > 0 ? (size + effectiveBlock - 1) / effectiveBlock : 0;

    for (qint64 index = 0; index < blockCount; ++index) {
        if (index < bitmap.size() && bitmap.at(static_cast<int>(index)) == QLatin1Char('1'))
            continue;
        const qint64 offset = index * effectiveBlock;
        const qint64 want = qMin(effectiveBlock, size - offset);
        if (!file.seek(offset)) {
            if (error)
                *error = QStringLiteral("定位本地文件失败：%1").arg(file.errorString());
            return false;
        }
        const QByteArray chunk = file.read(want);
        if (chunk.size() != want) {
            if (error)
                *error = QStringLiteral("读取分片失败（第 %1 块）").arg(index);
            return false;
        }
        const QString target = QStringLiteral("/v1/spool/uploads/%1?block=%2&offset=%3&crc32=%4")
                                   .arg(id)
                                   .arg(index)
                                   .arg(offset)
                                   .arg(Protocol::crc32Hex(chunk));
        const RawReply patched = withRetry(QStringLiteral("PATCH"), target, chunk,
                                           QStringLiteral("application/octet-stream"));
        if (!parseReply(patched, QStringLiteral("上传分片 %1").arg(index), nullptr, error))
            return false;
    }

    const RawReply committed = withRetry(
        QStringLiteral("POST"),
        QStringLiteral("/v1/spool/uploads/%1/commit").arg(id), QByteArray(),
        QStringLiteral("application/json"));
    if (!parseReply(committed, QStringLiteral("提交暂存对象"), &reply, error))
        return false;
    if (objectId)
        *objectId = id;
    Log::info(Log::listenerScope(),
              QStringLiteral("[SPOOL_UP] 已暂存 %1 → %2:%3（%4 字节，objectId=%5）")
                  .arg(localPath, targetSn, remotePath)
                  .arg(size)
                  .arg(id));
    return true;
}

bool CloudSpool::listObjects(QVector<ObjectInfo> *objects, QString *error)
{
    const RawReply reply = withRetry(QStringLiteral("GET"), QStringLiteral("/v1/spool/objects"),
                                     QByteArray(), QString());
    QJsonObject parsed;
    if (!parseReply(reply, QStringLiteral("查询暂存箱"), &parsed, error))
        return false;
    if (objects) {
        objects->clear();
        const QJsonArray array = parsed.value(QStringLiteral("objects")).toArray();
        for (const QJsonValue &value : array) {
            const QJsonObject item = value.toObject();
            ObjectInfo info;
            info.objectId = item.value(QStringLiteral("objectId")).toString();
            info.path = item.value(QStringLiteral("path")).toString();
            info.sha256 = item.value(QStringLiteral("sha256")).toString();
            info.blocks = item.value(QStringLiteral("blocks")).toString();
            info.fromSn = item.value(QStringLiteral("fromSn")).toString();
            info.size = static_cast<qint64>(item.value(QStringLiteral("size")).toDouble());
            info.blockSize = static_cast<qint64>(
                item.value(QStringLiteral("blockSize")).toDouble());
            if (!info.objectId.isEmpty())
                objects->append(info);
        }
    }
    return true;
}

bool CloudSpool::downloadObject(const ObjectInfo &object, const QString &finalPath,
                                QString *error)
{
    if (object.blockSize <= 0) {
        if (error)
            *error = QStringLiteral("暂存对象缺少分片大小");
        return false;
    }
    if (!FileService::ensureParentDir(finalPath, error))
        return false;
    const QString partPath = FileService::partPathFor(finalPath);
    QFile part(partPath);
    if (!part.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (error)
            *error = QStringLiteral("创建临时文件失败：%1").arg(part.errorString());
        return false;
    }
    const qint64 blockCount = object.size > 0
                                  ? (object.size + object.blockSize - 1) / object.blockSize
                                  : 0;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (qint64 index = 0; index < blockCount; ++index) {
        const QString target = QStringLiteral("/v1/spool/objects/%1?block=%2")
                                   .arg(object.objectId)
                                   .arg(index);
        const RawReply reply = withRetry(QStringLiteral("GET"), target, QByteArray(), QString());
        if (reply.status != 200) {
            if (error)
                *error = QStringLiteral("下载分片 %1 失败：HTTP %2 %3")
                             .arg(index)
                             .arg(reply.status)
                             .arg(reply.error);
            return false;
        }
        if (part.write(reply.body) != reply.body.size()) {
            if (error)
                *error = QStringLiteral("写入临时文件失败：%1").arg(part.errorString());
            return false;
        }
        hash.addData(reply.body);
    }
    part.close();
    if (!object.sha256.isEmpty() && digestOf(hash.result()).compare(object.sha256,
                                                                    Qt::CaseInsensitive) != 0) {
        if (error)
            *error = QStringLiteral("下载内容 SHA-256 与暂存记录不一致");
        return false;
    }
    QString commitError;
    if (FileService::commitPart(partPath, finalPath, true, &commitError)
        != FileService::CommitStatus::Ok) {
        if (error)
            *error = QStringLiteral("提交下载文件失败：%1").arg(commitError);
        return false;
    }
    Log::info(Log::listenerScope(),
              QStringLiteral("[SPOOL_DOWN] 已取回 %1 → %2（%3 字节，objectId=%4）")
                  .arg(object.path, finalPath)
                  .arg(object.size)
                  .arg(object.objectId));
    return true;
}

bool CloudSpool::removeObject(const QString &objectId, QString *error)
{
    const RawReply reply = withRetry(QStringLiteral("DELETE"),
                                     QStringLiteral("/v1/spool/objects/%1").arg(objectId),
                                     QByteArray(), QString());
    return parseReply(reply, QStringLiteral("删除暂存对象"), nullptr, error);
}
