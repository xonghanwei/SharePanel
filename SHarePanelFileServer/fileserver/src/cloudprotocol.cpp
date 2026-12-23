#include "cloudprotocol.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRandomGenerator>

#include "protocol.h"

namespace CloudProtocol {

namespace {

QString hexLower(const QByteArray &bytes)
{
    return QString::fromLatin1(bytes.toHex());
}

} // namespace

QByteArray encodeFrame(const QJsonObject &frameHeader, const QByteArray &payload)
{
    QByteArray line = QJsonDocument(frameHeader).toJson(QJsonDocument::Compact);
    line.append('\n');
    if (!payload.isEmpty()) {
        line.reserve(line.size() + payload.size());
        line.append(payload);
    }
    return line;
}

QJsonObject header(const QString &type, quint32 cid)
{
    QJsonObject object;
    object.insert(QStringLiteral("t"), type);
    object.insert(QStringLiteral("cid"), static_cast<double>(cid));
    object.insert(QStringLiteral("ts"), static_cast<double>(QDateTime::currentMSecsSinceEpoch()));
    return object;
}

QJsonObject dataHeader(quint32 cid, const QByteArray &payload)
{
    QJsonObject object = header(QString::fromLatin1(Type::kData), cid);
    object.insert(QStringLiteral("len"), payload.size());
    object.insert(QStringLiteral("crc"), Protocol::crc32Hex(payload));
    return object;
}

DecodeResult decodeFrame(QByteArray *buffer)
{
    DecodeResult result;
    if (!buffer || buffer->isEmpty())
        return result;

    const int newline = buffer->indexOf('\n');
    if (newline < 0) {
        if (buffer->size() > kMaxHeaderLine) {
            buffer->clear();
            result.status = DecodeStatus::Error;
            result.code = QString::fromLatin1(Code::kBadRequest);
            result.error = QStringLiteral("控制行超过 %1 字节").arg(kMaxHeaderLine);
        }
        return result;
    }

    bool ok = false;
    const QJsonObject frameHeader =
        Protocol::decode(buffer->left(newline), &ok);
    if (!ok) {
        buffer->remove(0, newline + 1);
        result.status = DecodeStatus::Error;
        result.code = QString::fromLatin1(Code::kBadRequest);
        result.error = QStringLiteral("控制行不是合法 JSON");
        return result;
    }

    const int payloadLen = frameHeader.value(QStringLiteral("len")).toInt(0);
    if (payloadLen < 0 || payloadLen > kMaxPayload) {
        buffer->remove(0, newline + 1);
        result.status = DecodeStatus::Error;
        result.code = QString::fromLatin1(Code::kBadRequest);
        result.error = QStringLiteral("负载长度非法：%1").arg(payloadLen);
        return result;
    }

    const int need = newline + 1 + payloadLen;
    if (buffer->size() < need)
        return result; // 序列化后不完整，等更多数据

    QByteArray payload = buffer->mid(newline + 1, payloadLen);
    buffer->remove(0, need);

    if (payloadLen > 0) {
        const QString expect = frameHeader.value(QStringLiteral("crc")).toString();
        if (expect.isEmpty() || !Protocol::crc32Matches(payload, expect)) {
            result.status = DecodeStatus::Error;
            result.code = QString::fromLatin1(Code::kBadRequest);
            result.error = QStringLiteral("数据帧 CRC32 校验失败");
            return result;
        }
    }

    result.status = DecodeStatus::Ok;
    result.frame.header = frameHeader;
    result.frame.payload = payload;
    return result;
}

QString newNonceHex()
{
    QByteArray bytes(16, Qt::Uninitialized);
    for (int i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<char>(QRandomGenerator::global()->bounded(256));
    return hexLower(bytes);
}

QByteArray macInput(const QString &sn, const QString &nonce, qint64 tsMs)
{
    return QByteArray(kMacPrefix) + sn.toUtf8() + ':' + nonce.toUtf8() + ':'
           + QByteArray::number(tsMs);
}

QString computeMac(const QByteArray &token, const QString &sn, const QString &nonce, qint64 tsMs)
{
    return Protocol::hmacSha256Hex(token, macInput(sn, nonce, tsMs));
}

bool constantTimeEquals(const QByteArray &a, const QByteArray &b)
{
    return Protocol::constantTimeEquals(a, b);
}

bool looksLikeSn(const QString &sn)
{
    if (!sn.startsWith(QLatin1String("FS-")))
        return false;
    if (sn.size() < 12 || sn.size() > 40)
        return false;
    for (const QChar ch : sn) {
        if (!(ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_')))
            return false;
    }
    return true;
}

QJsonObject helloMessage(const QString &sn, const QString &name, const QStringList &caps,
                         const QString &tokenId)
{
    QJsonObject object = header(QString::fromLatin1(Type::kHello));
    object.insert(QStringLiteral("sn"), sn);
    object.insert(QStringLiteral("name"), name);
    object.insert(QStringLiteral("ver"), QString::fromLatin1(kVersionText));
    QJsonArray capArray;
    for (const QString &cap : caps)
        capArray.append(cap);
    object.insert(QStringLiteral("caps"), capArray);
    if (!tokenId.isEmpty())
        object.insert(QStringLiteral("tokenId"), tokenId);
    return object;
}

QJsonObject challengeMessage(const QString &nonce, qint64 tsMs)
{
    QJsonObject object = header(QString::fromLatin1(Type::kAuth));
    object.insert(QStringLiteral("alg"), QStringLiteral("HMAC-SHA256"));
    object.insert(QStringLiteral("nonce"), nonce);
    object.insert(QStringLiteral("ts"), static_cast<double>(tsMs));
    return object;
}

QJsonObject authReplyMessage(const QString &mac, qint64 tsMs)
{
    QJsonObject object = header(QString::fromLatin1(Type::kAuth));
    object.insert(QStringLiteral("mac"), mac);
    object.insert(QStringLiteral("ts"), static_cast<double>(tsMs));
    return object;
}

QJsonObject readyMessage(const QString &sid, qint64 epoch, const QJsonObject &limits,
                         const QJsonObject &spool)
{
    QJsonObject object = header(QString::fromLatin1(Type::kReady));
    object.insert(QStringLiteral("sid"), sid);
    object.insert(QStringLiteral("epoch"), static_cast<double>(epoch));
    object.insert(QStringLiteral("limits"), limits);
    object.insert(QStringLiteral("spool"), spool);
    return object;
}

QJsonObject presenceMessage(const QString &sn, bool online, qint64 epoch)
{
    QJsonObject object = header(QString::fromLatin1(Type::kPresence));
    object.insert(QStringLiteral("sn"), sn);
    object.insert(QStringLiteral("online"), online);
    object.insert(QStringLiteral("epoch"), static_cast<double>(epoch));
    return object;
}

QJsonObject openMessage(quint32 cid, const QString &peer, const QString &op, const QString &path)
{
    QJsonObject object = header(QString::fromLatin1(Type::kOpen), cid);
    object.insert(QStringLiteral("peer"), peer);
    object.insert(QStringLiteral("op"), op);
    if (!path.isEmpty())
        object.insert(QStringLiteral("path"), path);
    return object;
}

QJsonObject openOkMessage(quint32 cid, const QString &peer, qint64 epoch)
{
    QJsonObject object = header(QString::fromLatin1(Type::kOpenOk), cid);
    object.insert(QStringLiteral("peer"), peer);
    object.insert(QStringLiteral("epoch"), static_cast<double>(epoch));
    return object;
}

QJsonObject openErrMessage(quint32 cid, const QString &code, bool retryable,
                           const QString &message)
{
    QJsonObject object = header(QString::fromLatin1(Type::kOpenErr), cid);
    object.insert(QStringLiteral("code"), code);
    object.insert(QStringLiteral("retryable"), retryable);
    object.insert(QStringLiteral("message"), message);
    return object;
}

QJsonObject windowMessage(quint32 cid, int credit)
{
    QJsonObject object = header(QString::fromLatin1(Type::kWindow), cid);
    object.insert(QStringLiteral("credit"), credit);
    return object;
}

QJsonObject closeMessage(quint32 cid, const QString &half, const QString &reason)
{
    QJsonObject object = header(QString::fromLatin1(Type::kClose), cid);
    object.insert(QStringLiteral("half"), half);
    if (!reason.isEmpty())
        object.insert(QStringLiteral("reason"), reason);
    return object;
}

QJsonObject errorMessage(const QString &code, const QString &message, bool retryable, quint32 cid)
{
    QJsonObject object = header(QString::fromLatin1(Type::kError), cid);
    object.insert(QStringLiteral("code"), code);
    object.insert(QStringLiteral("message"), message);
    object.insert(QStringLiteral("retryable"), retryable);
    return object;
}

QJsonObject pingMessage(qint64 tsMs)
{
    QJsonObject object = header(QString::fromLatin1(Type::kPing));
    object.insert(QStringLiteral("ts"), static_cast<double>(tsMs));
    return object;
}

QJsonObject pongMessage(qint64 tsMs)
{
    QJsonObject object = header(QString::fromLatin1(Type::kPong));
    object.insert(QStringLiteral("ts"), static_cast<double>(tsMs));
    return object;
}

bool isRetryable(const QString &code)
{
    return code == QLatin1String(Code::kBusy) || code == QLatin1String(Code::kRelayUnavailable)
           || code == QLatin1String(Code::kTimeout) || code == QLatin1String(Code::kInternal)
           || code == QLatin1String(Code::kNoSpace);
}

} // namespace CloudProtocol

namespace CloudTransport {

bool parseUrl(const QString &url, quint16 defaultPort, bool *tls, QString *host, quint16 *port,
              QString *error)
{
    const QString text = url.trimmed();
    const int sep = text.indexOf(QLatin1String("://"));
    if (sep <= 0) {
        if (error)
            *error = QStringLiteral("缺少 scheme（应为 fstls:// 或 fs://）：%1").arg(url);
        return false;
    }
    const QString scheme = text.left(sep).toLower();
    bool useTls = true;
    if (scheme == QLatin1String("fstls") || scheme == QLatin1String("https")) {
        useTls = true;
    } else if (scheme == QLatin1String("fs") || scheme == QLatin1String("http")) {
        useTls = false;
    } else {
        if (error)
            *error = QStringLiteral("不支持的 scheme：%1（应为 fstls 或 fs）").arg(scheme);
        return false;
    }

    QString rest = text.mid(sep + 3);
    const int slash = rest.indexOf(QLatin1Char('/'));
    if (slash >= 0)
        rest = rest.left(slash);
    QString hostText = rest;
    QString portText;
    const int colon = rest.lastIndexOf(QLatin1Char(':'));
    if (colon >= 0) {
        hostText = rest.left(colon);
        portText = rest.mid(colon + 1);
    }
    if (hostText.isEmpty()) {
        if (error)
            *error = QStringLiteral("缺少主机名：%1").arg(url);
        return false;
    }
    quint16 parsedPort = defaultPort;
    if (!portText.isEmpty()) {
        bool ok = false;
        const uint value = portText.toUInt(&ok);
        if (!ok || value == 0 || value > 65535) {
            if (error)
                *error = QStringLiteral("端口非法：%1").arg(portText);
            return false;
        }
        parsedPort = static_cast<quint16>(value);
    }
    if (tls)
        *tls = useTls;
    if (host)
        *host = hostText;
    if (port)
        *port = parsedPort;
    return true;
}

QString spoolUrlFor(const QString &tunnelUrl, quint16 defaultPort)
{
    bool tls = true;
    QString host;
    quint16 port = defaultPort;
    if (!parseUrl(tunnelUrl, defaultPort, &tls, &host, &port, nullptr))
        return QString();
    return QStringLiteral("%1://%2:%3")
        .arg(tls ? QStringLiteral("fstls") : QStringLiteral("fs"), host)
        .arg(static_cast<int>(port) + 1);
}

} // namespace CloudTransport
