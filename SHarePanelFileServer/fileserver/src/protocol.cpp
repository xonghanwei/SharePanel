#include "protocol.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QUuid>

#include <array>
#include <cstring>

namespace {

const std::array<quint32, 256> &crcTable()
{
    static const std::array<quint32, 256> table = [] {
        std::array<quint32, 256> values{};
        for (quint32 i = 0; i < 256; ++i) {
            quint32 c = i;
            for (int bit = 0; bit < 8; ++bit)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            values[i] = c;
        }
        return values;
    }();
    return table;
}

} // namespace

namespace Protocol {

void Crc32::reset()
{
    m_state = 0xFFFFFFFFu;
}

void Crc32::update(const char *data, qint64 length)
{
    const std::array<quint32, 256> &table = crcTable();
    quint32 c = m_state;
    for (qint64 i = 0; i < length; ++i)
        c = table[(c ^ static_cast<unsigned char>(data[i])) & 0xFFu] ^ (c >> 8);
    m_state = c;
}

quint32 Crc32::value() const
{
    return m_state ^ 0xFFFFFFFFu;
}

QString Crc32::hex() const
{
    return crc32ToHex(value());
}

quint32 crc32(const QByteArray &data)
{
    Crc32 crc;
    crc.update(data);
    return crc.value();
}

QString crc32ToHex(quint32 value)
{
    return QString::number(value, 16).rightJustified(8, QLatin1Char('0'));
}

QString crc32Hex(const QByteArray &data)
{
    return crc32ToHex(crc32(data));
}

bool crc32Matches(const QByteArray &data, const QString &expectedHex)
{
    return crc32ToHex(crc32(data)).compare(expectedHex, Qt::CaseInsensitive) == 0;
}

QByteArray encode(const QJsonObject &object)
{
    QByteArray line = QJsonDocument(object).toJson(QJsonDocument::Compact);
    line.append('\n');
    return line;
}

QJsonObject decode(const QByteArray &line, bool *ok)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(line, &parseError);
    if (ok)
        *ok = parseError.error == QJsonParseError::NoError && doc.isObject();
    return doc.object();
}

QJsonObject requestMessage(int version, const QString &id, const QString &op, const QString &path,
                           qint64 size, const QString &sha256, qint64 offset, bool resume,
                           bool overwrite, int chunk, const QString &blocks, qint64 blockSize,
                           qint64 metaSize, const QString &metaSha256, int parallel,
                           qint64 mtimeMs)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("req"));
    obj.insert(QStringLiteral("v"), version);
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("op"), op);
    obj.insert(QStringLiteral("path"), path);
    obj.insert(QStringLiteral("size"), static_cast<double>(size));
    obj.insert(QStringLiteral("sha256"), sha256);
    obj.insert(QStringLiteral("offset"), static_cast<double>(offset));
    obj.insert(QStringLiteral("resume"), resume);
    obj.insert(QStringLiteral("overwrite"), overwrite);
    obj.insert(QStringLiteral("chunk"), chunk);
    if (!blocks.isEmpty()) {
        obj.insert(QStringLiteral("blocks"), blocks);
        obj.insert(QStringLiteral("block"), static_cast<double>(blockSize));
        obj.insert(QStringLiteral("msize"), static_cast<double>(metaSize));
        obj.insert(QStringLiteral("msha"), metaSha256);
    }
    // 多段并行只在 v3 且显式大于 1 时下发，旧对端完全看不到该字段。
    if (version >= 3 && parallel > 1)
        obj.insert(QStringLiteral("par"), parallel);
    // 推送时可选携带源文件 mtime（字段 mt，毫秒），对端提交后回写，便于下次远端比对。
    if (op == QLatin1String("send") && mtimeMs >= 0)
        obj.insert(QStringLiteral("mt"), static_cast<double>(mtimeMs));
    return obj;
}

QJsonObject listRequestMessage(int version, const QString &id, const QString &path,
                               bool withHash)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("req"));
    obj.insert(QStringLiteral("v"), version);
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("op"), QStringLiteral("list"));
    obj.insert(QStringLiteral("path"), path);
    if (withHash)
        obj.insert(QStringLiteral("sha"), true);
    return obj;
}

QJsonObject deleteRequestMessage(int version, const QString &id, const QString &path)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("req"));
    obj.insert(QStringLiteral("v"), version);
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("op"), QStringLiteral("delete"));
    obj.insert(QStringLiteral("path"), path);
    return obj;
}

QJsonObject rmdirRequestMessage(int version, const QString &id, const QString &path)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("req"));
    obj.insert(QStringLiteral("v"), version);
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("op"), QStringLiteral("rmdir"));
    obj.insert(QStringLiteral("path"), path);
    return obj;
}

QJsonObject entryMessage(const QString &id, const QString &path, qint64 size, qint64 mtimeMs,
                         const QString &sha256)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("entry"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("path"), path);
    obj.insert(QStringLiteral("size"), static_cast<double>(size));
    if (mtimeMs >= 0)
        obj.insert(QStringLiteral("mt"), static_cast<double>(mtimeMs));
    if (!sha256.isEmpty())
        obj.insert(QStringLiteral("sha"), sha256);
    return obj;
}

QJsonObject listEndMessage(const QString &id, int count)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("list_end"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("count"), count);
    return obj;
}

QJsonObject beatMessage(const QString &id, const QString &stage, qint64 done, qint64 total)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("beat"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("stage"), stage);
    obj.insert(QStringLiteral("done"), static_cast<double>(done));
    obj.insert(QStringLiteral("total"), static_cast<double>(total));
    return obj;
}

QJsonObject readyMessage(int version, const QString &id, qint64 size, const QString &sha256,
                         qint64 offset, int chunk, const QString &blocks, qint64 blockSize,
                         int parallel)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("ready"));
    obj.insert(QStringLiteral("v"), version);
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("size"), static_cast<double>(size));
    obj.insert(QStringLiteral("sha256"), sha256);
    obj.insert(QStringLiteral("offset"), static_cast<double>(offset));
    obj.insert(QStringLiteral("chunk"), chunk);
    if (!blocks.isEmpty()) {
        obj.insert(QStringLiteral("blocks"), blocks);
        obj.insert(QStringLiteral("block"), static_cast<double>(blockSize));
    }
    // 只有服务端真正启用多段并行时才回显，客户端据此决定是否接受跨块乱序。
    if (parallel > 1)
        obj.insert(QStringLiteral("par"), parallel);
    return obj;
}

QJsonObject dataMessage(qint64 seq, qint64 offset, qint64 length, quint32 crc)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("data"));
    obj.insert(QStringLiteral("seq"), static_cast<double>(seq));
    obj.insert(QStringLiteral("offset"), static_cast<double>(offset));
    obj.insert(QStringLiteral("len"), static_cast<double>(length));
    obj.insert(QStringLiteral("crc32"), crc32ToHex(crc));
    return obj;
}

QJsonObject doneMessage(const QString &id, qint64 size, const QString &sha256, qint64 frames)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("done"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("size"), static_cast<double>(size));
    obj.insert(QStringLiteral("sha256"), sha256);
    obj.insert(QStringLiteral("frames"), static_cast<double>(frames));
    return obj;
}

QJsonObject okMessage(const QString &id, qint64 size, const QString &sha256, bool skipped,
                      bool verified)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("ok"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("size"), static_cast<double>(size));
    obj.insert(QStringLiteral("sha256"), sha256);
    obj.insert(QStringLiteral("skipped"), skipped);
    obj.insert(QStringLiteral("verified"), verified);
    return obj;
}

QJsonObject errorMessage(const QString &id, const QString &code, const QString &message,
                         bool retryable)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("error"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("code"), code);
    obj.insert(QStringLiteral("msg"), message);
    obj.insert(QStringLiteral("retryable"), retryable);
    return obj;
}

QJsonObject cancelMessage(const QString &id, const QString &reason)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("cancel"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("reason"), reason);
    return obj;
}

QJsonObject helloMessage(const QString &id, bool auth)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("hello"));
    obj.insert(QStringLiteral("v"), kVersion);
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("auth"), auth);
    return obj;
}

QJsonObject helloOkMessage(const QString &id, bool auth)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("hello_ok"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("auth"), auth);
    return obj;
}

QJsonObject challengeMessage(const QString &id, const QString &nonce)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("auth"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("alg"), QStringLiteral("hmac-sha256"));
    obj.insert(QStringLiteral("nonce"), nonce);
    return obj;
}

QJsonObject authReplyMessage(const QString &id, const QString &mac)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("auth"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("mac"), mac);
    return obj;
}

QString newNonceHex()
{
    QByteArray bytes;
    bytes.reserve(16);
    for (int i = 0; i < 4; ++i) {
        const quint32 value = QRandomGenerator::system()->generate();
        for (int shift = 24; shift >= 0; shift -= 8)
            bytes.append(static_cast<char>((value >> shift) & 0xFFu));
    }
    return QString::fromLatin1(bytes.toHex());
}

QByteArray authMacInput(const QString &nonce)
{
    return QByteArray(kAuthMacPrefix) + nonce.toLatin1();
}

QString hmacSha256Hex(const QByteArray &key, const QByteArray &message)
{
    constexpr int kBlockSize = 64;
    const QByteArray normalized = key.size() > kBlockSize
                                      ? QCryptographicHash::hash(key, QCryptographicHash::Sha256)
                                      : key;
    QByteArray block(kBlockSize, '\0');
    memcpy(block.data(), normalized.constData(), static_cast<size_t>(normalized.size()));

    QByteArray inner(kBlockSize, '\0');
    QByteArray outer(kBlockSize, '\0');
    for (int i = 0; i < kBlockSize; ++i) {
        const uchar byte = static_cast<uchar>(block.at(i));
        inner[i] = static_cast<char>(byte ^ 0x36u);
        outer[i] = static_cast<char>(byte ^ 0x5cu);
    }

    QByteArray innerHash = QCryptographicHash::hash(inner + message, QCryptographicHash::Sha256);
    innerHash = QCryptographicHash::hash(outer + innerHash, QCryptographicHash::Sha256);
    return QString::fromLatin1(innerHash.toHex());
}

bool constantTimeEquals(const QByteArray &a, const QByteArray &b)
{
    if (a.size() != b.size())
        return false;
    uchar diff = 0;
    for (int i = 0; i < a.size(); ++i)
        diff |= static_cast<uchar>(a.at(i) ^ b.at(i));
    return diff == 0;
}

bool isRetryable(const QString &code)
{
    return code == QLatin1String(ErrorCode::kBusy)
           || code == QLatin1String(ErrorCode::kBusyFile)
           || code == QLatin1String(ErrorCode::kTimeout)
           || code == QLatin1String(ErrorCode::kFrameCorrupt)
           || code == QLatin1String(ErrorCode::kHashMismatch);
}

QString newId()
{
    return QStringLiteral("fs-%1")
        .arg(QUuid::createUuid().toString(QUuid::WithoutBraces).left(8));
}

} // namespace Protocol
