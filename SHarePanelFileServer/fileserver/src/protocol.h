#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>

/**
 * 传输协议 v3：
 *   控制帧 = 一行 UTF-8 JSON（\n 结束），单行上限 kMaxControlLine
 *   数据帧 = 一行 JSON 头 + len 字节原始负载（负载附 CRC32 校验）
 *
 * 版本兼容：服务端同时接受 v=1/2/3 的请求；v1 数据帧没有 crc32 字段。
 * v3 在 v2 基础上增加块级续传：req/ready 携带 block（块大小）与 blocks（位图）。
 *
 * 可选鉴权扩展（不改版本号）：客户端先发 hello{auth:true}，服务端回
 * challenge（auth 帧，含随机 nonce），客户端回 auth{mac=HMAC-SHA256(key,"fsauth1:"+nonce)}，
 * 服务端校验通过后回 hello_ok。未启用 --auth-key 的双端不发送任何额外帧。
 */
namespace Protocol {

constexpr int kVersion = 3;

constexpr char kAuthMacPrefix[] = "fsauth1:";

constexpr int kMaxControlLine = 64 * 1024;
constexpr int kMaxPayload = 4 * 1024 * 1024;
constexpr int kMinChunk = 1024;
constexpr int kMaxChunk = kMaxPayload;
constexpr int kThrottleBytes = 2 * 1024 * 1024;

/**
 * 块级多段并行（P14）：单会话内同时补多个缺失块时的段数上限。
 * 仅在 v3 且 req.par > 1 时启用；对端不回显则保持串行。
 */
constexpr int kMinParallelBlocks = 1;
constexpr int kMaxParallelBlocks = 64;

/** 协议 error.code 取值 */
namespace ErrorCode {
constexpr char kBadRequest[] = "bad_request";
constexpr char kUnsupported[] = "unsupported";
constexpr char kNotFound[] = "not_found";
constexpr char kExists[] = "exists";
constexpr char kBusy[] = "busy";
constexpr char kBusyFile[] = "busy_file";
constexpr char kNoSpace[] = "no_space";
constexpr char kRangeInvalid[] = "range_invalid";
constexpr char kFrameCorrupt[] = "frame_corrupt";
constexpr char kHashMismatch[] = "hash_mismatch";
constexpr char kIoError[] = "io_error";
constexpr char kTimeout[] = "timeout";
constexpr char kAborted[] = "aborted";
constexpr char kUnauthorized[] = "unauthorized";
constexpr char kQuotaExceeded[] = "quota_exceeded";
constexpr char kInternal[] = "internal";
} // namespace ErrorCode

/** 增量 CRC-32/ISO-HDLC（反射多项式 0xEDB88320，与 zlib 一致） */
class Crc32
{
public:
    void reset();
    void update(const char *data, qint64 length);
    void update(const QByteArray &data) { update(data.constData(), data.size()); }
    /** 不改变内部状态地获取最终值 */
    quint32 value() const;
    QString hex() const;

private:
    quint32 m_state = 0xFFFFFFFFu;
};

quint32 crc32(const QByteArray &data);
QString crc32ToHex(quint32 value);
QString crc32Hex(const QByteArray &data);
bool crc32Matches(const QByteArray &data, const QString &expectedHex);

QByteArray encode(const QJsonObject &object);
QJsonObject decode(const QByteArray &line, bool *ok);

QJsonObject requestMessage(int version, const QString &id, const QString &op, const QString &path,
                           qint64 size, const QString &sha256, qint64 offset, bool resume,
                           bool overwrite, int chunk,
                           const QString &blocks = QString(), qint64 blockSize = 0,
                           qint64 metaSize = 0, const QString &metaSha256 = QString(),
                           int parallel = 1, qint64 mtimeMs = -1);

/**
 * 目录清单请求（v2 新增）：op=list，path 为对端目录。
 * withHash=true 时请求对端附带文件 SHA-256（可选字段 sha，不升版本）。
 */
QJsonObject listRequestMessage(int version, const QString &id, const QString &path,
                               bool withHash = false);
/**
 * 删除请求（v2 扩展）：op=delete，path 为对端文件相对路径。
 * 幂等：目标不存在同样返回 ok（skipped=true）；仅用于目录镜像同步（--delete）。
 */
QJsonObject deleteRequestMessage(int version, const QString &id, const QString &path);
/**
 * 删除空目录请求（v2 扩展）：op=rmdir，path 为对端目录相对路径。
 * 幂等：目标不存在或目录非空时返回 ok（skipped=true）；符号链接与非目录一律拒绝。
 * 用于目录镜像同步（--delete）删除因多余文件被删而变空的目录。
 */
QJsonObject rmdirRequestMessage(int version, const QString &id, const QString &path);
/**
 * 目录清单条目：path 为相对请求目录的路径（'/' 分隔）。
 * mtimeMs>=0 时附带修改时间（字段 mt，毫秒），sha256 非空时附带内容哈希（字段 sha）。
 * 两者都是可选字段：旧客户端忽略，旧服务端不发送时新客户端自动退化。
 */
QJsonObject entryMessage(const QString &id, const QString &path, qint64 size,
                         qint64 mtimeMs = -1, const QString &sha256 = QString());
/** 目录清单结束标记 */
QJsonObject listEndMessage(const QString &id, int count);
QJsonObject beatMessage(const QString &id, const QString &stage, qint64 done, qint64 total);
QJsonObject readyMessage(int version, const QString &id, qint64 size, const QString &sha256,
                         qint64 offset, int chunk, const QString &blocks = QString(),
                         qint64 blockSize = 0, int parallel = 1);
QJsonObject dataMessage(qint64 seq, qint64 offset, qint64 length, quint32 crc);
QJsonObject doneMessage(const QString &id, qint64 size, const QString &sha256, qint64 frames);
QJsonObject okMessage(const QString &id, qint64 size, const QString &sha256, bool skipped,
                      bool verified);
QJsonObject errorMessage(const QString &id, const QString &code, const QString &message,
                         bool retryable);
QJsonObject cancelMessage(const QString &id, const QString &reason);

/* ---- 可选握手鉴权（HMAC-SHA256） ---- */
/** hello 帧：客户端声明希望鉴权（auth=true） */
QJsonObject helloMessage(const QString &id, bool auth);
/** hello_ok 帧：auth=true 表示服务端已校验通过，false 表示对端未启用鉴权 */
QJsonObject helloOkMessage(const QString &id, bool auth);
/** 服务端挑战帧：t=auth，含 alg 与 nonce */
QJsonObject challengeMessage(const QString &id, const QString &nonce);
/** 客户端应答帧：t=auth，含 mac */
QJsonObject authReplyMessage(const QString &id, const QString &mac);

/** 生成 16 字节随机 nonce 的十六进制串（32 字符） */
QString newNonceHex();
/** HMAC 待签内容："fsauth1:" + nonce */
QByteArray authMacInput(const QString &nonce);
/** HMAC-SHA256 十六进制（小写）；key 为 --auth-key 的 UTF-8 字节 */
QString hmacSha256Hex(const QByteArray &key, const QByteArray &message);
/** 定长比较，避免时序侧信道 */
bool constantTimeEquals(const QByteArray &a, const QByteArray &b);

/** 是否会话级可重试错误（网络类错误由上层判定） */
bool isRetryable(const QString &code);

QString newId();

} // namespace Protocol
