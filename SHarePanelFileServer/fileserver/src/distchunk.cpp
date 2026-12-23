#include "distchunk.h"

#include <QCryptographicHash>
#include <QIODevice>
#include <QtEndian>

#include <algorithm>

#include "protocol.h"

namespace {

const char kMagicBytes[3] = {'F', 'D', '1'};

void appendU16(QByteArray *out, quint16 value)
{
    char buffer[2];
    qToBigEndian(value, buffer);
    out->append(buffer, 2);
}

void appendU32(QByteArray *out, quint32 value)
{
    char buffer[4];
    qToBigEndian(value, buffer);
    out->append(buffer, 4);
}

void appendU64(QByteArray *out, quint64 value)
{
    char buffer[8];
    qToBigEndian(value, buffer);
    out->append(buffer, 8);
}

void setError(QString *error, const QString &text)
{
    if (error)
        *error = text;
}

} // namespace

namespace DistChunk {

int maxDataBytesFor(int maxPayloadBytes, int topicBytes)
{
    if (maxPayloadBytes <= 0)
        return 0;
    // 固定头 5 字节 + QoS1 packetId 2 字节 + 分片头 21 字节均由同一预算扣除
    const qint64 budget = static_cast<qint64>(maxPayloadBytes) * 9 / 10 - topicBytes
                          - kHeaderBytes - 7;
    if (budget < kMinChunkBytes)
        return 0;
    qint64 aligned = (budget / 4096) * 4096;
    if (aligned > kMaxChunkBytes)
        aligned = kMaxChunkBytes;
    return static_cast<int>(aligned);
}

int chunkCount(qint64 size, int chunkSize)
{
    if (size <= 0 || chunkSize <= 0)
        return 0;
    return static_cast<int>((size + chunkSize - 1) / chunkSize);
}

bool readChunk(QIODevice &device, qint64 size, int chunkSize, quint32 index, QByteArray *data,
               QString *error)
{
    if (!data) {
        setError(error, QStringLiteral("分片数据输出为空"));
        return false;
    }
    if (chunkSize <= 0) {
        setError(error, QStringLiteral("分片大小非法：%1").arg(chunkSize));
        return false;
    }
    const qint64 offset = static_cast<qint64>(index) * chunkSize;
    if (offset >= size) {
        setError(error, QStringLiteral("分片序号越界：index=%1，文件大小 %2").arg(index).arg(size));
        return false;
    }
    const int want = static_cast<int>(qMin<qint64>(chunkSize, size - offset));
    if (!device.seek(offset)) {
        setError(error, QStringLiteral("定位分片失败：offset=%1").arg(offset));
        return false;
    }
    *data = device.read(want);
    if (data->size() != want) {
        setError(error, QStringLiteral("分片读取不完整：期望 %1 字节，实际 %2 字节")
                            .arg(want)
                            .arg(data->size()));
        return false;
    }
    return true;
}

QByteArray encode(const Header &header, const QByteArray &data)
{
    QByteArray packet;
    packet.reserve(kHeaderBytes + data.size());
    packet.append(kMagicBytes, 3);
    appendU16(&packet, header.fid);
    appendU32(&packet, header.index);
    appendU64(&packet, header.offset);
    appendU32(&packet, Protocol::crc32(data));
    packet.append(data);
    return packet;
}

bool decode(const QByteArray &packet, Header *header, QByteArray *data, QString *error)
{
    if (!header || !data) {
        setError(error, QStringLiteral("分片解码输出为空"));
        return false;
    }
    if (packet.size() < kHeaderBytes) {
        setError(error, QStringLiteral("分片报文过短：%1 字节").arg(packet.size()));
        return false;
    }
    if (qstrncmp(packet.constData(), kMagicBytes, 3) != 0) {
        setError(error, QStringLiteral("分片魔数非法"));
        return false;
    }
    header->fid = qFromBigEndian<quint16>(reinterpret_cast<const uchar *>(packet.constData() + 3));
    header->index =
        qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(packet.constData() + 5));
    header->offset =
        qFromBigEndian<quint64>(reinterpret_cast<const uchar *>(packet.constData() + 9));
    header->crc32 =
        qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(packet.constData() + 17));
    *data = packet.mid(kHeaderBytes);
    if (Protocol::crc32(*data) != header->crc32) {
        setError(error, QStringLiteral("分片 CRC 校验失败：index=%1").arg(header->index));
        return false;
    }
    return true;
}

QString sha256Hex(QIODevice &device, qint64 size, QString *error)
{
    if (size < 0) {
        setError(error, QStringLiteral("文件大小非法：%1").arg(size));
        return QString();
    }
    if (!device.seek(0)) {
        setError(error, QStringLiteral("无法回到文件开头计算哈希"));
        return QString();
    }
    QCryptographicHash hasher(QCryptographicHash::Sha256);
    qint64 remaining = size;
    while (remaining > 0) {
        const QByteArray block = device.read(qMin<qint64>(remaining, 1 << 20));
        if (block.isEmpty()) {
            setError(error, QStringLiteral("计算哈希时读取失败：剩余 %1 字节").arg(remaining));
            return QString();
        }
        hasher.addData(block);
        remaining -= block.size();
    }
    return QString::fromLatin1(hasher.result().toHex());
}

QString compressRanges(const QList<quint32> &indexes)
{
    if (indexes.isEmpty())
        return QString();
    QList<quint32> sorted = indexes;
    std::sort(sorted.begin(), sorted.end());
    QStringList parts;
    int start = sorted.first();
    int previous = start;
    for (int i = 1; i < sorted.size(); ++i) {
        const int current = static_cast<int>(sorted.at(i));
        if (current == previous + 1) {
            previous = current;
            continue;
        }
        parts.append(previous > start ? QStringLiteral("%1-%2").arg(start).arg(previous)
                                      : QString::number(start));
        start = current;
        previous = current;
    }
    parts.append(previous > start ? QStringLiteral("%1-%2").arg(start).arg(previous)
                                  : QString::number(start));
    return parts.join(QLatin1Char(','));
}

} // namespace DistChunk
