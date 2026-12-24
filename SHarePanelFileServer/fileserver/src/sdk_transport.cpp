#include "sdk_transport.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QString>
#include <QSysInfo>

#include <cstring>
#include <string>

#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Net/TcpControlChannel.h"
#include "protocol.h"

namespace {

using namespace sc::filetransfer;

constexpr quint32 kMaxSdkFrameBytes = 16u * 1024u * 1024u;

QString toHex(const std::uint8_t *data, std::size_t size)
{
    static constexpr char kHex[] = "0123456789abcdef";
    QString out;
    out.reserve(static_cast<qsizetype>(size * 2));
    for (std::size_t i = 0; i < size; ++i) {
        out.append(QLatin1Char(kHex[(data[i] >> 4) & 0x0Fu]));
        out.append(QLatin1Char(kHex[data[i] & 0x0Fu]));
    }
    return out;
}

bool fromHex(const QString &text, std::uint8_t *data, std::size_t size)
{
    if (text.size() != static_cast<qsizetype>(size * 2))
        return false;
    static constexpr char kHex[] = "0123456789abcdef";
    for (std::size_t i = 0; i < size; ++i) {
        const int hi = QString::fromLatin1(kHex).indexOf(text.at(static_cast<qsizetype>(i * 2)).toLower());
        const int lo = QString::fromLatin1(kHex).indexOf(text.at(static_cast<qsizetype>(i * 2 + 1)).toLower());
        if (hi < 0 || lo < 0)
            return false;
        data[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

QString digestToHex(const FileTransferDigest &digest)
{
    return toHex(digest.data(), digest.size());
}

bool hexToDigest(const QString &text, FileTransferDigest *digest)
{
    if (text.isEmpty()) {
        digest->fill(0);
        return true;
    }
    return fromHex(text, digest->data(), digest->size());
}

FileTransferId transferIdFromText(const QString &text)
{
    FileTransferId id{};
    if (fromHex(text, id.data(), id.size()))
        return id;
    const QByteArray hash = QCryptographicHash::hash(
        text.toUtf8(), QCryptographicHash::Md5);
    std::memcpy(id.data(), hash.constData(), qMin<std::size_t>(id.size(), static_cast<std::size_t>(hash.size())));
    return id;
}

FileOperation operationFromText(const QString &op)
{
    if (op == QLatin1String("pull")) return FileOperation::Pull;
    if (op == QLatin1String("list")) return FileOperation::List;
    if (op == QLatin1String("delete")) return FileOperation::Delete;
    if (op == QLatin1String("rmdir")) return FileOperation::Rmdir;
    if (op == QLatin1String("mkdir")) return FileOperation::Mkdir;
    return FileOperation::Send;
}

QString operationToText(FileOperation op)
{
    switch (op) {
    case FileOperation::Pull: return QStringLiteral("pull");
    case FileOperation::List: return QStringLiteral("list");
    case FileOperation::Delete: return QStringLiteral("delete");
    case FileOperation::Rmdir: return QStringLiteral("rmdir");
    case FileOperation::Mkdir: return QStringLiteral("mkdir");
    case FileOperation::SyncPush:
    case FileOperation::SyncPull:
    case FileOperation::Sync: return QStringLiteral("sync");
    case FileOperation::Send: break;
    }
    return QStringLiteral("send");
}

ErrorCode errorCodeFromText(const QString &code)
{
    if (code == QLatin1String("bad_request")) return ErrorCode::InvalidFrame;
    if (code == QLatin1String("unsupported")) return ErrorCode::Unsupported;
    if (code == QLatin1String("not_found")) return ErrorCode::FileNotFound;
    if (code == QLatin1String("exists")) return ErrorCode::PathRejected;
    if (code == QLatin1String("busy")) return ErrorCode::Busy;
    if (code == QLatin1String("busy_file")) return ErrorCode::BusyFile;
    if (code == QLatin1String("no_space")) return ErrorCode::NoSpace;
    if (code == QLatin1String("range_invalid")) return ErrorCode::SequenceMismatch;
    if (code == QLatin1String("frame_corrupt")) return ErrorCode::FrameCorrupt;
    if (code == QLatin1String("hash_mismatch")) return ErrorCode::ChecksumMismatch;
    if (code == QLatin1String("io_error")) return ErrorCode::IoError;
    if (code == QLatin1String("timeout")) return ErrorCode::Timeout;
    if (code == QLatin1String("aborted")) return ErrorCode::Cancelled;
    if (code == QLatin1String("unauthorized")) return ErrorCode::Unauthorized;
    if (code == QLatin1String("quota_exceeded")) return ErrorCode::QuotaExceeded;
    if (code == QLatin1String("internal")) return ErrorCode::Internal;
    return ErrorCode::InvalidFrame;
}

QString errorCodeToText(std::uint8_t code)
{
    switch (static_cast<ErrorCode>(code)) {
    case ErrorCode::InvalidFrame: return Protocol::ErrorCode::kBadRequest;
    case ErrorCode::Unsupported: return Protocol::ErrorCode::kUnsupported;
    case ErrorCode::FileNotFound: return Protocol::ErrorCode::kNotFound;
    case ErrorCode::PathRejected: return Protocol::ErrorCode::kExists;
    case ErrorCode::Busy: return Protocol::ErrorCode::kBusy;
    case ErrorCode::BusyFile: return Protocol::ErrorCode::kBusyFile;
    case ErrorCode::NoSpace: return Protocol::ErrorCode::kNoSpace;
    case ErrorCode::SequenceMismatch: return Protocol::ErrorCode::kRangeInvalid;
    case ErrorCode::FrameCorrupt: return Protocol::ErrorCode::kFrameCorrupt;
    case ErrorCode::ChecksumMismatch: return Protocol::ErrorCode::kHashMismatch;
    case ErrorCode::IoError: return Protocol::ErrorCode::kIoError;
    case ErrorCode::Timeout: return Protocol::ErrorCode::kTimeout;
    case ErrorCode::Cancelled: return Protocol::ErrorCode::kAborted;
    case ErrorCode::Unauthorized: return Protocol::ErrorCode::kUnauthorized;
    case ErrorCode::QuotaExceeded: return Protocol::ErrorCode::kQuotaExceeded;
    case ErrorCode::Internal: return Protocol::ErrorCode::kInternal;
    default: return Protocol::ErrorCode::kBadRequest;
    }
}

} // namespace

bool SdkFileTransport::isAuthFrame(const QJsonObject &obj)
{
    const QString t = obj.value(QStringLiteral("t")).toString();
    return t == QLatin1String("hello") || t == QLatin1String("hello_ok") ||
           t == QLatin1String("challenge") || t == QLatin1String("auth");
}

QString SdkFileTransport::defaultLocalGuid(const QString &nodeName)
{
    const QString seed = QSysInfo::machineHostName() + QLatin1Char('|') + nodeName;
    const QByteArray digest = QCryptographicHash::hash(seed.toUtf8(), QCryptographicHash::Md5);
    return QStringLiteral("guid-fileserver-") + QString::fromLatin1(digest.toHex());
}

SdkFileTransport::SdkFileTransport(QTcpSocket *socket,
                                   const QString &selfGuid,
                                   WaitForData waitForData,
                                   FlushSocket flushSocket,
                                   WriteBytes writeBytes,
                                   Throttle throttle)
    : m_socket(socket)
    , m_selfGuid(selfGuid)
    , m_waitForData(std::move(waitForData))
    , m_flushSocket(std::move(flushSocket))
    , m_writeBytes(std::move(writeBytes))
    , m_throttle(std::move(throttle))
{
}

void SdkFileTransport::reset()
{
    m_rx.clear();
    m_rxPos = 0;
    m_transferId.clear();
    m_context = TransferContext{};
    m_pending.clear();
}

bool SdkFileTransport::ensureBuffered(QString *code, QString *message)
{
    if (m_rx.size() - m_rxPos > 0)
        return true;
    if (!m_waitForData || !m_waitForData(code, message))
        return false;
    m_rx.append(m_socket->readAll());
    compactRx();
    return m_rx.size() - m_rxPos > 0;
}

void SdkFileTransport::compactRx()
{
    if (m_rxPos <= 0)
        return;
    if (m_rxPos >= m_rx.size()) {
        m_rx.clear();
        m_rxPos = 0;
        return;
    }
    if (m_rxPos >= 512 * 1024 || m_rxPos * 2 >= m_rx.size()) {
        m_rx.remove(0, m_rxPos);
        m_rxPos = 0;
    }
}

bool SdkFileTransport::readLegacyLine(QJsonObject *obj, QByteArray *payload,
                                      QString *code, QString *message)
{
    for (;;) {
        const int newline = m_rx.indexOf('\n', m_rxPos);
        if (newline >= 0) {
            const int length = newline - m_rxPos;
            if (length > Protocol::kMaxControlLine)
                return false;
            const QByteArray line = m_rx.mid(m_rxPos, length);
            m_rxPos = newline + 1;
            bool ok = false;
            *obj = Protocol::decode(line, &ok);
            if (!ok)
                return false;
            const qint64 len = static_cast<qint64>(obj->value(QStringLiteral("len")).toDouble(-1));
            if (len > 0) {
                if (len > Protocol::kMaxPayload)
                    return false;
                while (m_rx.size() - m_rxPos < len) {
                    if (!m_waitForData || !m_waitForData(code, message))
                        return false;
                    m_rx.append(m_socket->readAll());
                }
                *payload = m_rx.mid(m_rxPos, static_cast<int>(len));
                m_rxPos += static_cast<int>(len);
            } else {
                payload->clear();
            }
            compactRx();
            return true;
        }
        if (m_rx.size() - m_rxPos > Protocol::kMaxControlLine)
            return false;
        if (!m_waitForData || !m_waitForData(code, message))
            return false;
        m_rx.append(m_socket->readAll());
    }
}

bool SdkFileTransport::readFrame(QJsonObject *obj, QByteArray *payload,
                                 QString *code, QString *message)
{
    if (!m_pending.empty()) {
        Frame frame = std::move(m_pending.front());
        m_pending.erase(m_pending.begin());
        *obj = std::move(frame.obj);
        *payload = std::move(frame.payload);
        return true;
    }

    if (!ensureBuffered(code, message))
        return false;

    if (m_legacy)
        return readLegacyLine(obj, payload, code, message);

    // 首字节 '{' 表示 JSON 行：可能是鉴权前导帧，也可能是兼容旧 v3 行协议的客户端。
    if (m_rx.at(m_rxPos) == '{') {
        if (!readLegacyLine(obj, payload, code, message))
            return false;
        if (!isAuthFrame(*obj))
            m_legacy = true;
        return true;
    }

    return readSdkFrame(obj, payload, code, message);
}

void SdkFileTransport::rememberContext(const QJsonObject &obj)
{
    const QString type = obj.value(QStringLiteral("t")).toString();
    if (type != QLatin1String("req") && type != QLatin1String("ready") &&
        type != QLatin1String("data"))
        return;
    if (type == QLatin1String("req")) {
        m_context.pull = obj.value(QStringLiteral("op")).toString() ==
                         QLatin1String("pull");
    }
    const QString id = obj.value(QStringLiteral("id")).toString();
    if (!id.isEmpty())
        m_transferId = id;
    const double size = obj.value(QStringLiteral("size")).toDouble(0);
    const double chunk = obj.value(QStringLiteral("chunk")).toDouble(0);
    if (size > 0)
        m_context.totalSize = static_cast<quint64>(size);
    if (chunk > 0)
        m_context.chunkSize = static_cast<quint32>(chunk);
}

bool SdkFileTransport::readSdkFrame(QJsonObject *obj, QByteArray *payload,
                                    QString *code, QString *message)
{
    // 4 字节大端帧长度（TcpFrame::encode），随后是 FileTransferCodec::encode 的载荷。
    for (;;) {
        const int available = m_rx.size() - m_rxPos;
        if (available >= 4) {
            const auto b0 = static_cast<quint8>(m_rx.at(m_rxPos));
            const auto b1 = static_cast<quint8>(m_rx.at(m_rxPos + 1));
            const auto b2 = static_cast<quint8>(m_rx.at(m_rxPos + 2));
            const auto b3 = static_cast<quint8>(m_rx.at(m_rxPos + 3));
            const quint32 length = (quint32(b0) << 24) | (quint32(b1) << 16) |
                                   (quint32(b2) << 8) | quint32(b3);
            if (length == 0 || length > kMaxSdkFrameBytes)
                return false;
            if (available >= 4 + static_cast<int>(length)) {
                const QByteArray frame = m_rx.mid(m_rxPos + 4, static_cast<int>(length));
                m_rxPos += 4 + static_cast<int>(length);
                compactRx();

                const sc::Bytes wire(frame.constBegin(), frame.constEnd());
                sc::GroupDataRouting routing;
                sc::Bytes body;
                if (sc::decodeGroupDataMessage(wire, &routing, &body)) {
                    if (!routing.guid.empty())
                        m_peerGuid = QString::fromStdString(routing.guid);
                    else if (!routing.senderGuid.empty())
                        m_peerGuid = QString::fromStdString(routing.senderGuid);
                }
                FileTransferMessage decoded;
                std::string error;
                if (!FileTransferCodec::decode(wire, &decoded, &error))
                    return false;
                QString convertError;
                if (!fromSdkMessage(decoded, obj, payload, &convertError))
                    return false;
                rememberContext(*obj);
                return true;
            }
        }
        if (!m_waitForData || !m_waitForData(code, message))
            return false;
        m_rx.append(m_socket->readAll());
    }
}

bool SdkFileTransport::fromSdkMessage(const FileTransferMessage &src,
                                      QJsonObject *obj, QByteArray *payload,
                                      QString *error)
{
    auto fail = [error](const char *reason) {
        if (error) *error = reason;
        return false;
    };

    const QString id = QString::fromStdString(FileTransferCodec::transferIdToString(src.transferId));
    obj->insert(QStringLiteral("id"), id);
    payload->clear();

    switch (src.type) {
    case MessageType::Req: {
        obj->insert(QStringLiteral("t"), QStringLiteral("req"));
        obj->insert(QStringLiteral("v"), static_cast<int>(src.protocolVersion));
        // SDK FileTransferService::pullFile keeps operation at its default Send
        // and expresses direction via TransferFlagPull; honour the flag so the
        // v3 InboundSession serves the file from this server's store-dir.
        const FileOperation op = (src.flags & TransferFlagPull) != 0
                                     ? FileOperation::Pull : src.operation;
        obj->insert(QStringLiteral("op"), operationToText(op));
        obj->insert(QStringLiteral("path"), QString::fromStdString(src.path));
        obj->insert(QStringLiteral("size"), static_cast<double>(src.totalSize));
        obj->insert(QStringLiteral("offset"), static_cast<double>(src.offset));
        obj->insert(QStringLiteral("resume"), (src.flags & TransferFlagResume) != 0);
        obj->insert(QStringLiteral("overwrite"), (src.flags & TransferFlagOverwrite) != 0);
        obj->insert(QStringLiteral("chunk"), static_cast<int>(src.chunkSize));
        const QString sha = digestToHex(src.sha256);
        if (!sha.isEmpty() && sha != QString(64, QLatin1Char('0')))
            obj->insert(QStringLiteral("sha256"), sha);
        if ((src.flags & TransferFlagWithHash) != 0)
            obj->insert(QStringLiteral("sha"), true);
        if (!src.bitmap.empty()) {
            obj->insert(QStringLiteral("blocks"),
                        toHex(src.bitmap.data(), src.bitmap.size()));
            obj->insert(QStringLiteral("block"), static_cast<double>(src.blockSize));
        }
        if (src.parallel > 1)
            obj->insert(QStringLiteral("par"), static_cast<int>(src.parallel));
        if (src.mtimeMs > 0)
            obj->insert(QStringLiteral("mt"), static_cast<double>(src.mtimeMs));
        return true;
    }
    case MessageType::Ready: {
        obj->insert(QStringLiteral("t"), QStringLiteral("ready"));
        obj->insert(QStringLiteral("v"), static_cast<int>(src.protocolVersion));
        obj->insert(QStringLiteral("size"), static_cast<double>(src.totalSize));
        obj->insert(QStringLiteral("sha256"), digestToHex(src.sha256));
        obj->insert(QStringLiteral("offset"), static_cast<double>(src.offset));
        obj->insert(QStringLiteral("chunk"), static_cast<int>(src.chunkSize));
        if (!src.bitmap.empty()) {
            obj->insert(QStringLiteral("blocks"),
                        toHex(src.bitmap.data(), src.bitmap.size()));
            obj->insert(QStringLiteral("block"), static_cast<double>(src.blockSize));
        }
        if (src.parallel > 1)
            obj->insert(QStringLiteral("par"), static_cast<int>(src.parallel));
        return true;
    }
    case MessageType::Data: {
        obj->insert(QStringLiteral("t"), QStringLiteral("data"));
        // SDK 块描述符使用 0-based index，v3 数据帧 seq 从 1 开始。
        obj->insert(QStringLiteral("seq"), static_cast<double>(src.sequence) + 1.0);
        obj->insert(QStringLiteral("offset"), static_cast<double>(src.offset));
        obj->insert(QStringLiteral("len"), static_cast<double>(src.payload.size()));
        obj->insert(QStringLiteral("size"), static_cast<double>(src.totalSize));
        obj->insert(QStringLiteral("chunk"), static_cast<double>(src.chunkSize));
        // SDK Body 已用 CRC32C 校验块描述；v3 状态机按 CRC32/ISO-HDLC 校验载荷。
        const QByteArray bytes(reinterpret_cast<const char *>(src.payload.data()),
                               static_cast<qsizetype>(src.payload.size()));
        obj->insert(QStringLiteral("crc32"), Protocol::crc32Hex(bytes));
        *payload = bytes;
        return true;
    }
    case MessageType::Done: {
        obj->insert(QStringLiteral("t"), QStringLiteral("done"));
        obj->insert(QStringLiteral("size"), static_cast<double>(src.totalSize));
        obj->insert(QStringLiteral("sha256"), digestToHex(src.sha256));
        obj->insert(QStringLiteral("frames"), static_cast<double>(src.count));
        return true;
    }
    case MessageType::Ok: {
        obj->insert(QStringLiteral("t"), QStringLiteral("ok"));
        obj->insert(QStringLiteral("size"), static_cast<double>(src.totalSize));
        obj->insert(QStringLiteral("sha256"), digestToHex(src.sha256));
        obj->insert(QStringLiteral("skipped"), src.skipped);
        obj->insert(QStringLiteral("verified"), src.verified);
        return true;
    }
    case MessageType::Error: {
        obj->insert(QStringLiteral("t"), QStringLiteral("error"));
        const QString codeText = errorCodeToText(src.code);
        obj->insert(QStringLiteral("code"), codeText);
        obj->insert(QStringLiteral("msg"), QString::fromStdString(src.error));
        obj->insert(QStringLiteral("retryable"), Protocol::isRetryable(codeText));
        return true;
    }
    case MessageType::Cancel: {
        obj->insert(QStringLiteral("t"), QStringLiteral("cancel"));
        obj->insert(QStringLiteral("reason"), QString::fromStdString(src.error));
        return true;
    }
    case MessageType::ListEntry: {
        for (const FileListEntry &entry : src.entries) {
            QJsonObject one;
            one.insert(QStringLiteral("t"), QStringLiteral("entry"));
            one.insert(QStringLiteral("id"), id);
            one.insert(QStringLiteral("path"), QString::fromStdString(entry.path));
            one.insert(QStringLiteral("size"), static_cast<double>(entry.size));
            if (entry.mtimeMs > 0)
                one.insert(QStringLiteral("mt"), static_cast<double>(entry.mtimeMs));
            if (entry.hasSha256)
                one.insert(QStringLiteral("sha"), digestToHex(entry.sha256));
            m_pending.push_back(Frame{std::move(one), {}});
        }
        if (m_pending.empty())
            return fail("empty list entry");
        Frame first = std::move(m_pending.front());
        m_pending.erase(m_pending.begin());
        *obj = std::move(first.obj);
        return true;
    }
    case MessageType::ListEnd: {
        obj->insert(QStringLiteral("t"), QStringLiteral("list_end"));
        obj->insert(QStringLiteral("count"), static_cast<int>(src.count));
        return true;
    }
    case MessageType::Progress: {
        obj->insert(QStringLiteral("t"), QStringLiteral("beat"));
        obj->insert(QStringLiteral("stage"), QString::fromStdString(src.error));
        obj->insert(QStringLiteral("done"), static_cast<double>(src.offset));
        obj->insert(QStringLiteral("total"), static_cast<double>(src.totalSize));
        return true;
    }
    default:
        return fail("unsupported SDK message type");
    }
}

bool SdkFileTransport::toSdkMessage(const QJsonObject &obj, const QByteArray &payload,
                                    FileTransferMessage *out, QString *error)
{
    auto fail = [error](const char *reason) {
        if (error) *error = QString::fromLatin1(reason);
        return false;
    };

    const QString type = obj.value(QStringLiteral("t")).toString();
    const QString id = obj.value(QStringLiteral("id")).toString();
    out->transferId = transferIdFromText(id);
    out->protocolVersion = kFileProtocolVersion;
    out->path = obj.value(QStringLiteral("path")).toString().toStdString();
    out->totalSize = static_cast<std::uint64_t>(obj.value(QStringLiteral("size")).toDouble(0));
    out->offset = static_cast<std::uint64_t>(obj.value(QStringLiteral("offset")).toDouble(0));
    out->sequence = static_cast<std::uint32_t>(obj.value(QStringLiteral("seq")).toDouble(0));
    out->count = static_cast<std::uint32_t>(obj.value(QStringLiteral("count")).toDouble(
        obj.value(QStringLiteral("frames")).toDouble(0)));
    out->skipped = obj.value(QStringLiteral("skipped")).toBool(false);
    out->verified = obj.value(QStringLiteral("verified")).toBool(false);
    out->mtimeMs = static_cast<std::uint64_t>(obj.value(QStringLiteral("mt")).toDouble(0));
    out->chunkSize = static_cast<std::uint32_t>(obj.value(QStringLiteral("chunk")).toDouble(0));
    out->blockSize = static_cast<std::uint32_t>(obj.value(QStringLiteral("block")).toDouble(0));
    out->parallel = static_cast<std::uint32_t>(obj.value(QStringLiteral("par")).toDouble(1));
    out->error = obj.value(QStringLiteral("msg")).toString().toStdString();
    // Every frame of a pull transfer (ready/data/done/ok) must carry
    // TransferFlagPull so SDK FileTransferService recognises the direction.
    out->flags = m_context.pull ? TransferFlagPull : TransferFlagPush;
    if (m_context.pull)
        out->operation = FileOperation::Pull;

    const QString sha = obj.value(QStringLiteral("sha256")).toString();
    if (!hexToDigest(sha, &out->sha256))
        return fail("invalid sha256");

    const QString blocks = obj.value(QStringLiteral("blocks")).toString();
    out->bitmap.clear();
    if (!blocks.isEmpty()) {
        const QByteArray raw = QByteArray::fromHex(blocks.toLatin1());
        out->bitmap.assign(raw.constBegin(), raw.constEnd());
    }

    if (!payload.isEmpty()) {
        out->payload.assign(payload.constBegin(), payload.constEnd());
        out->length = static_cast<std::uint32_t>(payload.size());
    }

    if (type == QLatin1String("req")) {
        out->type = MessageType::Req;
        out->operation = operationFromText(obj.value(QStringLiteral("op")).toString());
        std::uint8_t flags = m_context.pull ? TransferFlagPull : TransferFlagPush;
        if (out->operation == FileOperation::Pull)
            flags |= TransferFlagPull;
        if (obj.value(QStringLiteral("resume")).toBool(false))
            flags |= TransferFlagResume;
        if (obj.value(QStringLiteral("overwrite")).toBool(false))
            flags |= TransferFlagOverwrite;
        if (obj.value(QStringLiteral("sha")).toBool(false))
            flags |= TransferFlagWithHash;
        if (obj.value(QStringLiteral("mt")).isDouble())
            flags |= TransferFlagWithMtime;
        if (out->parallel > 1)
            flags |= TransferFlagParallel;
        out->flags = flags;
        return true;
    }
    if (type == QLatin1String("ready")) {
        out->type = MessageType::Ready;
        return true;
    }
    if (type == QLatin1String("data")) {
        out->type = MessageType::Data;
        // v3 seq 从 1 开始，SDK FileBlockCodec 描述符 index 从 0 开始。
        const double seq = obj.value(QStringLiteral("seq")).toDouble(1);
        out->sequence = seq > 0 ? static_cast<std::uint32_t>(seq - 1) : 0;
        return true;
    }
    if (type == QLatin1String("done")) {
        out->type = MessageType::Done;
        return true;
    }
    if (type == QLatin1String("ok")) {
        out->type = MessageType::Ok;
        return true;
    }
    if (type == QLatin1String("error")) {
        out->type = MessageType::Error;
        out->code = static_cast<std::uint8_t>(
            errorCodeFromText(obj.value(QStringLiteral("code")).toString()));
        if (out->error.empty())
            out->error = obj.value(QStringLiteral("msg")).toString().toStdString();
        return true;
    }
    if (type == QLatin1String("cancel")) {
        out->type = MessageType::Cancel;
        out->error = obj.value(QStringLiteral("reason")).toString().toStdString();
        return true;
    }
    if (type == QLatin1String("entry")) {
        out->type = MessageType::ListEntry;
        FileListEntry entry;
        entry.path = out->path;
        entry.size = out->totalSize;
        entry.mtimeMs = out->mtimeMs;
        entry.hasSha256 = sha.size() == 64;
        if (entry.hasSha256)
            entry.sha256 = out->sha256;
        out->entries.push_back(entry);
        return true;
    }
    if (type == QLatin1String("list_end")) {
        out->type = MessageType::ListEnd;
        return true;
    }
    if (type == QLatin1String("beat")) {
        out->type = MessageType::Progress;
        out->error = obj.value(QStringLiteral("stage")).toString().toStdString();
        out->offset = static_cast<std::uint64_t>(obj.value(QStringLiteral("done")).toDouble(0));
        out->totalSize = static_cast<std::uint64_t>(obj.value(QStringLiteral("total")).toDouble(0));
        return true;
    }
    return fail("unknown v3 frame type");
}

bool SdkFileTransport::writeFrame(const QJsonObject &obj, const QByteArray &payload,
                                  QString *error)
{
    if (isAuthFrame(obj)) {
        return m_writeBytes(Protocol::encode(obj), error);
    }

    if (m_legacy) {
        QByteArray legacy = Protocol::encode(obj);
        legacy.append(payload);
        if (m_throttle)
            m_throttle(payload.size());
        if (!m_writeBytes(legacy, error))
            return false;
        if (m_flushSocket && !m_flushSocket(error))
            return false;
        return true;
    }

    // 数据帧自身不带 id/size/chunk；补充同一连接协商出的上下文，供 SDK FileBlockCodec
    // 校验块描述符（index*chunkSize == offset、offset+length <= totalSize）。
    QJsonObject framedObj = obj;
    if (framedObj.value(QStringLiteral("id")).toString().isEmpty() && !m_transferId.isEmpty())
        framedObj.insert(QStringLiteral("id"), m_transferId);
    if (framedObj.value(QStringLiteral("t")).toString() == QLatin1String("data")) {
        if (!framedObj.contains(QStringLiteral("size")) && m_context.totalSize > 0)
            framedObj.insert(QStringLiteral("size"), static_cast<double>(m_context.totalSize));
        if (!framedObj.contains(QStringLiteral("chunk")) && m_context.chunkSize > 0)
            framedObj.insert(QStringLiteral("chunk"), static_cast<double>(m_context.chunkSize));
    }

    FileTransferMessage message;
    QString convertError;
    if (!toSdkMessage(framedObj, payload, &message, &convertError)) {
        if (error) *error = convertError;
        return false;
    }
    rememberContext(framedObj);

    const sc::Bytes wire = FileTransferCodec::encode(
        message, m_selfGuid.toStdString(), m_peerGuid.toStdString());
    if (wire.empty()) {
        if (error) *error = QStringLiteral("SDK FileTransferCodec::encode 失败");
        return false;
    }
    const QByteArray framed = sc::TcpFrame::encode(sc::bytesToQByteArray(wire));
    if (m_throttle)
        m_throttle(payload.size());
    if (!m_writeBytes(framed, error))
        return false;
    if (m_flushSocket && !m_flushSocket(error))
        return false;
    return true;
}
