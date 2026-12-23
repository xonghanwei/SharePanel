#pragma once

#include <QByteArray>
#include <QList>
#include <QString>

class QIODevice;

/**
 * MQTT 文件分发：分片规则与二进制分片报文。
 *
 * 单包结构（总长 21 + data）：
 *   magic "FD1"(3) | fid u16(2) | index u32(4) | offset u64(8) | crc32 u32(4) | data
 * 所有整数均为网络字节序；crc32 覆盖 data（CRC-32/ISO-HDLC，与协议层一致）。
 *
 * 分片大小由发起节点统一决定并写入清单，接收节点只读取不换算，
 * 保证两端对 offset = index × chunkSize 的推导完全一致。
 */
namespace DistChunk {

/** 分片固定头长度（字节） */
constexpr int kHeaderBytes = 21;
/** 默认分片数据大小：128 KiB（256 KiB 单包上限下的稳妥取值） */
constexpr int kDefaultChunkBytes = 128 * 1024;
constexpr int kMinChunkBytes = 4 * 1024;
/** 上限：为 256 KiB 单包留出主题与协议固定头开销 */
constexpr int kMaxChunkBytes = 240 * 1024;

struct Header {
    quint16 fid = 0;    ///< 文件序号（清单内 fid）
    quint32 index = 0;  ///< 分片序号，从 0 起
    quint64 offset = 0; ///< 期望写入偏移，必须等于 index × chunkSize
    quint32 crc32 = 0;  ///< data 的校验值
};

/**
 * 由单包上限与主题字节数推导分片数据大小：
 *   budget = maxPayload × 0.9 − topicBytes − 21 − 7（固定头 5 + packetId 2）
 * 结果向下按 4 KiB 对齐并夹在 [4 KiB, 240 KiB]；预算不足返回 0（表示不可分发）。
 */
int maxDataBytesFor(int maxPayloadBytes, int topicBytes);

/** 文件分片数；size <= 0 返回 0 */
int chunkCount(qint64 size, int chunkSize);

/** 读取指定分片（最后一片可能短于 chunkSize）；失败时写 error */
bool readChunk(QIODevice &device, qint64 size, int chunkSize, quint32 index, QByteArray *data,
               QString *error);

/** 编码为可直接作为 MQTT 负载发布的分片报文（内部计算 crc32） */
QByteArray encode(const Header &header, const QByteArray &data);

/** 解码并校验魔数、长度、CRC32；失败时写 error */
bool decode(const QByteArray &packet, Header *header, QByteArray *data, QString *error);

/** 计算文件 SHA-256（小写十六进制）；失败时写 error */
QString sha256Hex(QIODevice &device, qint64 size, QString *error);

/** 缺片序号压缩为区间串，例如 "3-7,129,4095"；无缺片返回空串 */
QString compressRanges(const QList<quint32> &indexes);

} // namespace DistChunk
