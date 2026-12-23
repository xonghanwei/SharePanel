#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

/**
 * 云端中转协议 fsrelay/1 的公共实现（云端与单节点共用同一份代码）。
 *
 * 帧格式与本地传输协议 v3 完全一致，便于复用 Crc32 与既有调试经验：
 *   控制帧 = 一行 UTF-8 JSON（\n 结束），单行上限 kMaxHeaderLine
 *   数据帧 = 一行 JSON 头 + len 字节原始负载（负载附 CRC32）
 *
 * 外层消息负责"隧道/通道"，内层仍是原样的协议 v3 帧（云端不解析其内容）。
 */
namespace CloudProtocol {

constexpr int kVersion = 1;
constexpr char kVersionText[] = "fsrelay/1";
/** 握手签名前缀："fsrelay1:" + sn + ":" + nonce + ":" + tsMs */
constexpr char kMacPrefix[] = "fsrelay1:";

constexpr int kMaxHeaderLine = 64 * 1024;
constexpr int kMaxPayload = 4 * 1024 * 1024;

/** 帧类型 */
namespace Type {
constexpr char kHello[] = "hello";
constexpr char kAuth[] = "auth";
constexpr char kReady[] = "ready";
constexpr char kPing[] = "ping";
constexpr char kPong[] = "pong";
constexpr char kPresence[] = "presence";
constexpr char kOpen[] = "open";
constexpr char kOpenAck[] = "open_ack";
constexpr char kOpenOk[] = "open_ok";
constexpr char kOpenErr[] = "open_err";
constexpr char kData[] = "data";
constexpr char kWindow[] = "window";
constexpr char kClose[] = "close";
constexpr char kStat[] = "stat";
constexpr char kDrain[] = "drain";
constexpr char kError[] = "error";
} // namespace Type

/** 错误码：与本地协议的 ErrorCode 对齐，另有 5 个中转专用码 */
namespace Code {
constexpr char kBadRequest[] = "bad_request";
constexpr char kUnsupported[] = "unsupported";
constexpr char kNotFound[] = "not_found";
constexpr char kExists[] = "exists";
constexpr char kBusy[] = "busy";
constexpr char kNoSpace[] = "no_space";
constexpr char kTimeout[] = "timeout";
constexpr char kInternal[] = "internal";
constexpr char kUnauthorized[] = "unauthorized";
constexpr char kForbidden[] = "forbidden";
constexpr char kSuperseded[] = "superseded";
constexpr char kTargetOffline[] = "target_offline";
constexpr char kRelayUnavailable[] = "relay_unavailable";
constexpr char kSpoolExpired[] = "spool_expired";
constexpr char kTlsFailed[] = "tls_verify_failed";
} // namespace Code

struct Frame {
    QJsonObject header;
    QByteArray payload;
};

enum class DecodeStatus { Ok, NeedMore, Error };

struct DecodeResult {
    DecodeStatus status = DecodeStatus::NeedMore;
    Frame frame;
    QString error; // status=Error 时的原因（协议级描述）
    QString code;  // status=Error 时的错误码（CloudProtocol::Code）
};

/** 编码一帧（头 + 可选负载），返回待发送字节 */
QByteArray encodeFrame(const QJsonObject &header, const QByteArray &payload = QByteArray());

/** 便捷构造：控制帧 */
QJsonObject header(const QString &type, quint32 cid = 0);

/** 便捷构造：数据帧头（含 len 与 crc） */
QJsonObject dataHeader(quint32 cid, const QByteArray &payload);

/** 从缓冲区头部解析一帧并就地消费；NeedMore 时缓冲保持不变 */
DecodeResult decodeFrame(QByteArray *buffer);

/** 增量帧缓冲：append() 后反复 next()，直到 NeedMore */
class FrameBuffer
{
public:
    void append(const QByteArray &bytes) { m_buffer.append(bytes); }
    DecodeResult next() { return decodeFrame(&m_buffer); }
    void clear() { m_buffer.clear(); }
    int buffered() const { return m_buffer.size(); }

private:
    QByteArray m_buffer;
};

/* ---- 鉴权（HMAC-SHA256 挑战-应答，绑定 SN） ---- */
QString newNonceHex();
QByteArray macInput(const QString &sn, const QString &nonce, qint64 tsMs);
/** mac = HMAC-SHA256(token, macInput(sn, nonce, tsMs))，十六进制小写 */
QString computeMac(const QByteArray &token, const QString &sn, const QString &nonce, qint64 tsMs);
bool constantTimeEquals(const QByteArray &a, const QByteArray &b);

/** SN 形态校验：FS-YYYYMMDD-XXXXXX（与 NodeConfig 一致，避免云端依赖节点配置类） */
bool looksLikeSn(const QString &sn);

/* ---- 常用消息构造 ---- */
QJsonObject helloMessage(const QString &sn, const QString &name, const QStringList &caps,
                         const QString &tokenId);
QJsonObject challengeMessage(const QString &nonce, qint64 tsMs);
QJsonObject authReplyMessage(const QString &mac, qint64 tsMs);
QJsonObject readyMessage(const QString &sid, qint64 epoch, const QJsonObject &limits,
                         const QJsonObject &spool);
QJsonObject presenceMessage(const QString &sn, bool online, qint64 epoch);
QJsonObject openMessage(quint32 cid, const QString &peer, const QString &op, const QString &path);
QJsonObject openOkMessage(quint32 cid, const QString &peer, qint64 epoch);
QJsonObject openErrMessage(quint32 cid, const QString &code, bool retryable,
                           const QString &message);
QJsonObject windowMessage(quint32 cid, int credit);
QJsonObject closeMessage(quint32 cid, const QString &half, const QString &reason);
QJsonObject errorMessage(const QString &code, const QString &message, bool retryable,
                         quint32 cid = 0);
QJsonObject pingMessage(qint64 tsMs);
QJsonObject pongMessage(qint64 tsMs);

bool isRetryable(const QString &code);

} // namespace CloudProtocol

/**
 * 中转端点 URL 解析：fstls://host[:port]（TLS）或 fs://host[:port]（明文），
 * 同时接受 https/http 别名。缺省端口用 defaultPort 补齐。
 */
namespace CloudTransport {
bool parseUrl(const QString &url, quint16 defaultPort, bool *tls, QString *host, quint16 *port,
              QString *error);
/** 由中转入口推导暂存 REST 入口（scheme 不变，端口 +1） */
QString spoolUrlFor(const QString &tunnelUrl, quint16 defaultPort = 9700);
} // namespace CloudTransport
