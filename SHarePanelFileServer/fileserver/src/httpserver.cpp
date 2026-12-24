#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include "httpserver.h"

#include "SharePanel/Logging/UnifiedLog.h"
#include "autostart.h"
#include "cloudlink.h"
#include "distmanager.h"
#include "cloudoptions.h"
#include "cloudprotocol.h"
#include "discovery.h"
#include "fileservice.h"
#include "fileindex.h"
#include "log.h"
#include "quotastate.h"
#include "seedmaintainer.h"
#include "sdk_transport.h"
#include "transfermanager.h"
#include "webui.h"

#include <QByteArray>
#include <QAbstractSocket>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRunnable>
#include <QSet>
#include <QSysInfo>
#include <QTcpSocket>
#include <QThreadPool>
#include <QUrl>

#include <cerrno>
#include <cstring>

#if defined(SP_ENABLE_DROGON_WEB) && defined(__linux__)
#include "SharePanel/Web/DrogonQtBridge.h"
#endif

namespace {

constexpr int kHeaderLimit = 16 * 1024;
/** 等请求头的上限：浏览器常开预连接但不发请求，超时要短，避免占满工作线程。 */
constexpr int kHeaderWaitMs = 3000;
/** 上传/下载过程中单次等待的上限 */
constexpr int kIdleMs = 30000;
constexpr qint64 kChunk = 256 * 1024;
/** 发送缓冲的高水位：超过后等待内核取走，避免大文件下载把内存撑爆。 */
constexpr qint64 kSendHighWater = 4 * 1024 * 1024;

// 内嵌 Web 控制台见 webui.h

} // namespace

struct HttpRequest
{
    QByteArray method;
    QString path;
    QString query;
    qint64 contentLength = -1;
};

/** Web API 处理器共享的上下文 */
struct WebContext {
    const ServerConfig *config = nullptr;
    NodeConfig *node = nullptr;
    Discovery *discovery = nullptr;
    SeedMaintainer *seeds = nullptr;
    TransferManager *transfers = nullptr;
    CloudLink *cloud = nullptr;
    DistManager *dist = nullptr;
};

/**
 * 响应/请求体传输抽象：旧 QTcpSocket 工作线程与 Drogon 并行栈共用同一套路由处理器。
 * 旧 socket 路径零行为变化；Drogon 路径用内存缓冲承接完整 HTTP 响应。
 */
class HttpResponseSink
{
public:
    virtual ~HttpResponseSink() = default;
    virtual qint64 write(const char *data, qint64 len) = 0;
    virtual qint64 bytesToWrite() const = 0;
    virtual bool waitForBytesWritten(int msecs) = 0;
    virtual qint64 bytesAvailable() const = 0;
    virtual bool waitForReadyRead(int msecs) = 0;
    virtual QByteArray read(qint64 maxSize) = 0;
    virtual QByteArray readAll() = 0;
    virtual void disconnectFromHost() = 0;
    virtual bool waitForDisconnected(int msecs) = 0;
};

class SocketSink final : public HttpResponseSink
{
public:
    explicit SocketSink(QTcpSocket &socket) : m_socket(socket) {}
    qint64 write(const char *data, qint64 len) override { return m_socket.write(data, len); }
    qint64 bytesToWrite() const override { return m_socket.bytesToWrite(); }
    bool waitForBytesWritten(int msecs) override { return m_socket.waitForBytesWritten(msecs); }
    qint64 bytesAvailable() const override { return m_socket.bytesAvailable(); }
    bool waitForReadyRead(int msecs) override { return m_socket.waitForReadyRead(msecs); }
    QByteArray read(qint64 maxSize) override { return m_socket.read(maxSize); }
    QByteArray readAll() override { return m_socket.readAll(); }
    void disconnectFromHost() override { m_socket.disconnectFromHost(); }
    bool waitForDisconnected(int msecs) override { return m_socket.waitForDisconnected(msecs); }
private:
    QTcpSocket &m_socket;
};

class BufferSink final : public HttpResponseSink
{
public:
    qint64 write(const char *data, qint64 len) override {
        m_buffer.append(data, static_cast<int>(len));
        return len;
    }
    qint64 bytesToWrite() const override { return 0; }
    bool waitForBytesWritten(int) override { return true; }
    qint64 bytesAvailable() const override { return m_pending.size(); }
    bool waitForReadyRead(int) override { return !m_pending.isEmpty(); }
    QByteArray read(qint64 maxSize) override {
        const QByteArray out = m_pending.left(static_cast<int>(maxSize));
        m_pending.remove(0, out.size());
        return out;
    }
    QByteArray readAll() override {
        const QByteArray out = m_pending;
        m_pending.clear();
        return out;
    }
    void disconnectFromHost() override {}
    bool waitForDisconnected(int) override { return true; }
    const QByteArray &buffer() const { return m_buffer; }
    void setPending(const QByteArray &data) { m_pending = data; }
private:
    QByteArray m_buffer;
    QByteArray m_pending;
};

namespace {

QByteArray statusText(int code)
{
    switch (code) {
    case 200: return QByteArrayLiteral("OK");
    case 400: return QByteArrayLiteral("Bad Request");
    case 404: return QByteArrayLiteral("Not Found");
    case 405: return QByteArrayLiteral("Method Not Allowed");
    case 411: return QByteArrayLiteral("Length Required");
    case 431: return QByteArrayLiteral("Request Header Fields Too Large");
    case 500: return QByteArrayLiteral("Internal Server Error");
    case 502: return QByteArrayLiteral("Bad Gateway");
    case 507: return QByteArrayLiteral("Insufficient Storage");
    default: return QByteArrayLiteral("Error");
    }
}

void sendRaw(HttpResponseSink &socket, const QByteArray &data)
{
    qint64 sent = 0;
    while (sent < data.size()) {
        const qint64 n = socket.write(data.constData() + sent, data.size() - sent);
        if (n <= 0)
            return;
        sent += n;
        // 只有积压超过高水位才等，否则小响应会白等到超时（浏览器侧已收完却占着线程）。
        if (socket.bytesToWrite() > kSendHighWater && !socket.waitForBytesWritten(kIdleMs))
            return;
    }
}

void sendResponse(HttpResponseSink &socket, int code, const QByteArray &contentType,
                  const QByteArray &body, const QByteArray &extra = QByteArray())
{
    QByteArray head;
    head += "HTTP/1.1 " + QByteArray::number(code) + ' ' + statusText(code) + "\r\n";
    head += "Content-Type: " + contentType + "\r\n";
    head += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    head += "Cache-Control: no-store\r\n";
    if (!extra.isEmpty())
        head += extra;
    head += "Connection: close\r\n\r\n";
    sendRaw(socket, head + body);
}

void sendJson(HttpResponseSink &socket, int code, const QJsonObject &object)
{
    const QByteArray body = QJsonDocument(object).toJson(QJsonDocument::Compact);
    sendResponse(socket, code, QByteArrayLiteral("application/json; charset=utf-8"), body);
}

void sendError(HttpResponseSink &socket, int code, const QString &message)
{
    QJsonObject object;
    object.insert(QStringLiteral("ok"), false);
    object.insert(QStringLiteral("error"), message);
    sendJson(socket, code, object);
}

QString decodeComponent(QString text)
{
    text.replace(QLatin1Char('+'), QLatin1Char(' '));
    return QUrl::fromPercentEncoding(text.toUtf8());
}

QHash<QString, QString> parseQuery(const QString &raw)
{
    QHash<QString, QString> result;
    const QStringList pairs = raw.split(QLatin1Char('&'), Qt::SkipEmptyParts);
    for (const QString &pair : pairs) {
        const int eq = pair.indexOf(QLatin1Char('='));
        const QString key = eq >= 0 ? pair.left(eq) : pair;
        const QString value = eq >= 0 ? pair.mid(eq + 1) : QString();
        result.insert(decodeComponent(key), decodeComponent(value));
    }
    return result;
}

QByteArray percentEncode(const QByteArray &input)
{
    QByteArray out;
    out.reserve(input.size());
    static const char hex[] = "0123456789ABCDEF";
    for (const char ch : input) {
        const unsigned char c = static_cast<unsigned char>(ch);
        const bool safe = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')
                          || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.'
                          || c == '~';
        if (safe) {
            out.append(ch);
        } else {
            out.append('%');
            out.append(hex[c >> 4]);
            out.append(hex[c & 0x0F]);
        }
    }
    return out;
}

/** 目录为空或 "." 时直接返回 store-dir，其余走统一路径沙箱。 */
bool resolvePath(const ServerConfig &config, const QString &rel, QString *abs, QString *error)
{
    const QString trimmed = rel.trimmed();
    if (trimmed.isEmpty() || trimmed == QLatin1String(".")
        || trimmed == QLatin1String("./")) {
        *abs = config.storeDir;
        return true;
    }
    return FileService::resolveRemotePath(config.storeDir, trimmed, config.allowAnyPath, abs,
                                          error);
}

QString joinRel(const QString &dir, const QString &name)
{
    if (dir.isEmpty() || dir == QLatin1String("."))
        return name;
    return dir + QLatin1Char('/') + name;
}

bool isHiddenName(const QString &name)
{
    return name.startsWith(QLatin1Char('.'));
}

void handleList(HttpResponseSink &socket, const ServerConfig &config, const QString &rel)
{
    QString abs;
    QString error;
    if (!resolvePath(config, rel, &abs, &error)) {
        sendError(socket, 400, error);
        return;
    }
    const QFileInfo info(abs);
    if (!info.isDir()) {
        sendError(socket, 400, QStringLiteral("不是目录：%1").arg(rel));
        return;
    }

    const QFileInfoList children =
        QDir(abs).entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden,
                                QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);
    QJsonArray entries;
    for (const QFileInfo &child : children) {
        const QString name = child.fileName();
        if (isHiddenName(name))
            continue;
        if (child.isDir() && name == QLatin1String(".locks"))
            continue;
        QJsonObject entry;
        entry.insert(QStringLiteral("name"), name);
        entry.insert(QStringLiteral("dir"), child.isDir());
        entry.insert(QStringLiteral("size"), child.isDir() ? 0 : child.size());
        entry.insert(QStringLiteral("mtime"), child.lastModified().toSecsSinceEpoch());
        entries.append(entry);
    }

    QJsonObject root;
    root.insert(QStringLiteral("ok"), true);
    root.insert(QStringLiteral("path"), rel.isEmpty() ? QStringLiteral(".") : rel);
    root.insert(QStringLiteral("entries"), entries);
    sendJson(socket, 200, root);
}

void handleDownload(HttpResponseSink &socket, const ServerConfig &config, const QString &rel)
{
    QString abs;
    QString error;
    if (!resolvePath(config, rel, &abs, &error)) {
        sendError(socket, 400, error);
        return;
    }
    const QFileInfo info(abs);
    if (!info.isFile()) {
        sendError(socket, 404, QStringLiteral("文件不存在：%1").arg(rel));
        return;
    }
    QFile file(abs);
    if (!file.open(QIODevice::ReadOnly)) {
        sendError(socket, 500, QStringLiteral("无法打开文件：%1").arg(file.errorString()));
        return;
    }

    QByteArray asciiName = info.fileName().toLatin1();
    for (char &ch : asciiName) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c > 0x7E || ch == '"' || ch == '\\')
            ch = '_';
    }

    QByteArray head;
    head += "HTTP/1.1 200 OK\r\n";
    head += "Content-Type: application/octet-stream\r\n";
    head += "Content-Length: " + QByteArray::number(file.size()) + "\r\n";
    head += "Content-Disposition: attachment; filename=\"" + asciiName + "\"; filename*=UTF-8''"
            + percentEncode(info.fileName().toUtf8()) + "\r\n";
    head += "Cache-Control: no-store\r\n";
    head += "Connection: close\r\n\r\n";
    sendRaw(socket, head);

    while (!file.atEnd()) {
        const QByteArray chunk = file.read(kChunk);
        if (chunk.isEmpty())
            break;
        sendRaw(socket, chunk);
    }
}

QString sanitizeName(const QString &raw)
{
    QString name = raw;
    const int slash = qMax(name.lastIndexOf(QLatin1Char('/')), name.lastIndexOf(QLatin1Char('\\')));
    if (slash >= 0)
        name = name.mid(slash + 1);
    name = name.trimmed();
    if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String(".."))
        return QString();
    return name;
}

void handleUpload(HttpResponseSink &socket, const WebContext &ctx, const HttpRequest &request,
                  const QByteArray &pending)
{
    const ServerConfig &config = *ctx.config;
    const QHash<QString, QString> query = parseQuery(request.query);
    const QString dir = query.value(QStringLiteral("dir"));
    const QString name = sanitizeName(query.value(QStringLiteral("name")));
    const int root = query.value(QStringLiteral("root"), QStringLiteral("-1")).toInt();
    if (name.isEmpty()) {
        sendError(socket, 400, QStringLiteral("文件名不合法"));
        return;
    }
    if (request.contentLength < 0) {
        sendError(socket, 411, QStringLiteral("缺少 Content-Length"));
        return;
    }

    QString absDir;
    QString error;
    if (root >= 0 ? !ctx.node->resolveForWrite(root, dir, &absDir, &error)
                  : !resolvePath(config, dir, &absDir, &error)) {
        sendError(socket, 400, error);
        return;
    }
    if (!QFileInfo(absDir).isDir()) {
        sendError(socket, 400, QStringLiteral("目标目录不存在：%1").arg(dir));
        return;
    }

    QString resolvedTarget;
    if (root >= 0 ? !ctx.node->resolveForWrite(root, joinRel(dir, name), &resolvedTarget, &error)
                  : !resolvePath(config, joinRel(dir, name), &resolvedTarget, &error)) {
        sendError(socket, 400, error);
        return;
    }

    const QString relPath = joinRel(dir, name);
    const bool chunked = query.contains(QStringLiteral("offset"))
                         || query.contains(QStringLiteral("total"));
    const qint64 replaced = QFileInfo(resolvedTarget).isFile() ? QFileInfo(resolvedTarget).size() : 0;

    // 分片模式：total 为文件总大小，offset 为该分片在文件中的起点（也是续传位置）。
    qint64 totalSize = request.contentLength;
    qint64 startOffset = 0;
    if (chunked) {
        bool okNumber = false;
        totalSize = query.value(QStringLiteral("total")).toLongLong(&okNumber);
        if (!okNumber || totalSize < 0) {
            sendError(socket, 400, QStringLiteral("分片上传缺少有效的 total"));
            return;
        }
        startOffset = query.value(QStringLiteral("offset"), QStringLiteral("0"))
                          .toLongLong(&okNumber);
        if (!okNumber || startOffset < 0 || startOffset > totalSize) {
            sendError(socket, 400, QStringLiteral("分片上传的 offset 不合法"));
            return;
        }
        if (startOffset + request.contentLength > totalSize) {
            sendError(socket, 400, QStringLiteral("分片越界：offset + 长度超过 total"));
            return;
        }

        // 续传：客户端给的 offset 必须与已落盘的 .part 长度一致，
        // 不一致时回 409 并带上实际长度，由浏览器从实际位置重新续传。
        const QString resumePart = FileService::partPathFor(resolvedTarget);
        const qint64 existing =
            QFileInfo(resumePart).isFile() ? QFileInfo(resumePart).size() : 0;
        if (existing != startOffset) {
            QJsonObject body;
            body.insert(QStringLiteral("ok"), false);
            body.insert(QStringLiteral("error"), QStringLiteral("offset 不连续"));
            body.insert(QStringLiteral("offset"), static_cast<double>(existing));
            body.insert(QStringLiteral("total"), static_cast<double>(totalSize));
            sendJson(socket, 409, body);
            return;
        }
    }

    if (config.quota && config.quota->enabled()) {
        QString scope;
        QString message;
        const qint64 incoming = chunked ? totalSize : request.contentLength;
        if (!config.quota->check(relPath, incoming, replaced, &scope, &message)) {
            sendError(socket, 507, message);
            return;
        }
    }
    // 每个分片都校验剩余空间，避免半个大文件写满磁盘。
    if (!FileService::checkDiskSpace(absDir, request.contentLength, &error)) {
        sendError(socket, 507, error);
        return;
    }

    const QString partPath = FileService::partPathFor(resolvedTarget);
    QFile part(partPath);
    if (chunked) {
        if (!part.open(QIODevice::ReadWrite)) {
            sendError(socket, 500,
                      QStringLiteral("无法写入临时文件：%1").arg(part.errorString()));
            return;
        }
        if (part.size() != startOffset || !part.seek(startOffset)) {
            const qint64 actual = part.size();
            part.close();
            QJsonObject body;
            body.insert(QStringLiteral("ok"), false);
            body.insert(QStringLiteral("error"), QStringLiteral("offset 不连续"));
            body.insert(QStringLiteral("offset"), static_cast<double>(actual));
            body.insert(QStringLiteral("total"), static_cast<double>(totalSize));
            sendJson(socket, 409, body);
            return;
        }
    } else if (!part.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        sendError(socket, 500, QStringLiteral("无法写入临时文件：%1").arg(part.errorString()));
        return;
    }

    qint64 written = 0;
    bool ok = true;
    QString failure;

    const QByteArray first = pending.left(static_cast<int>(
        qMin<qint64>(pending.size(), request.contentLength)));
    if (!first.isEmpty()) {
        if (part.write(first) != first.size()) {
            ok = false;
            failure = QStringLiteral("写入失败：%1").arg(part.errorString());
        } else {
            written += first.size();
        }
    }

    while (ok && written < request.contentLength) {
        // 先把已在缓冲/内核中的数据读走，再等待新数据：Linux 上 waitForReadyRead
        // 在接收积压未清空时会误判超时，导致大文件上传中途失败。
        if (socket.bytesAvailable() <= 0 && !socket.waitForReadyRead(kIdleMs)) {
            ok = false;
            failure = QStringLiteral("接收超时（已收 %1 / %2 字节）")
                          .arg(written)
                          .arg(request.contentLength);
            break;
        }
        const QByteArray chunk =
            socket.read(qMin<qint64>(kChunk, request.contentLength - written));
        if (chunk.isEmpty())
            continue;
        if (part.write(chunk) != chunk.size()) {
            ok = false;
            failure = QStringLiteral("写入失败：%1").arg(part.errorString());
            break;
        }
        written += chunk.size();
    }

    const qint64 newSize = startOffset + written;
    if (!ok) {
        part.close();
        if (chunked) {
            // 分片模式保留 .part，浏览器带实际 offset 继续续传
            QJsonObject body;
            body.insert(QStringLiteral("ok"), false);
            body.insert(QStringLiteral("error"), failure);
            body.insert(QStringLiteral("offset"), static_cast<double>(newSize));
            body.insert(QStringLiteral("total"), static_cast<double>(totalSize));
            sendJson(socket, 400, body);
        } else {
            QFile::remove(partPath);
            sendError(socket, 400, failure);
        }
        return;
    }

    if (chunked && newSize < totalSize) {
        part.flush();
        part.close();
        QJsonObject body;
        body.insert(QStringLiteral("ok"), true);
        body.insert(QStringLiteral("name"), name);
        body.insert(QStringLiteral("offset"), static_cast<double>(newSize));
        body.insert(QStringLiteral("total"), static_cast<double>(totalSize));
        body.insert(QStringLiteral("complete"), false);
        sendJson(socket, 200, body);
        return;
    }

    if (!FileService::syncFile(part, &error)) {
        ok = false;
        failure = error;
    }
    part.close();

    if (!ok) {
        if (!chunked)
            QFile::remove(partPath);
        QJsonObject body;
        body.insert(QStringLiteral("ok"), false);
        body.insert(QStringLiteral("error"), failure);
        body.insert(QStringLiteral("offset"), static_cast<double>(newSize));
        body.insert(QStringLiteral("total"), static_cast<double>(totalSize));
        sendJson(socket, 400, body);
        return;
    }

    QFile::remove(FileService::metaPathFor(resolvedTarget));
    const FileService::CommitStatus status =
        FileService::commitPart(partPath, resolvedTarget, true, &error);
    if (status != FileService::CommitStatus::Ok) {
        QFile::remove(partPath);
        sendError(socket, 500, error);
        return;
    }
    const qint64 finalSize = chunked ? totalSize : written;
    if (config.quota && config.quota->enabled())
        config.quota->commit(relPath, finalSize, replaced);

    QJsonObject result;
    result.insert(QStringLiteral("ok"), true);
    result.insert(QStringLiteral("name"), name);
    result.insert(QStringLiteral("size"), static_cast<double>(finalSize));
    result.insert(QStringLiteral("offset"), static_cast<double>(finalSize));
    result.insert(QStringLiteral("total"), static_cast<double>(finalSize));
    result.insert(QStringLiteral("complete"), true);
    sendJson(socket, 200, result);
}

/** 上传前查询续传位置：已有 .part 的长度、目标文件是否已存在 */
void handleUploadStatus(HttpResponseSink &socket, const WebContext &ctx,
                        const QHash<QString, QString> &query)
{
    const ServerConfig &config = *ctx.config;
    const QString dir = query.value(QStringLiteral("dir"));
    const QString name = sanitizeName(query.value(QStringLiteral("name")));
    const int root = query.value(QStringLiteral("root"), QStringLiteral("-1")).toInt();
    if (name.isEmpty()) {
        sendError(socket, 400, QStringLiteral("文件名不合法"));
        return;
    }

    QString abs;
    QString error;
    if (root >= 0 ? !ctx.node->resolveForWrite(root, joinRel(dir, name), &abs, &error)
                  : !resolvePath(config, joinRel(dir, name), &abs, &error)) {
        sendError(socket, 400, error);
        return;
    }

    const QFileInfo finalInfo(abs);
    const QFileInfo partInfo(FileService::partPathFor(abs));
    QJsonObject object;
    object.insert(QStringLiteral("ok"), true);
    object.insert(QStringLiteral("name"), name);
    object.insert(QStringLiteral("offset"),
                  static_cast<double>(partInfo.isFile() ? partInfo.size() : 0));
    object.insert(QStringLiteral("complete"), finalInfo.isFile());
    object.insert(QStringLiteral("size"),
                  static_cast<double>(finalInfo.isFile() ? finalInfo.size() : 0));
    sendJson(socket, 200, object);
}

class ConnectionTask : public QRunnable
{
public:
    ConnectionTask(HttpServer *server, qintptr descriptor)
        : m_server(server), m_descriptor(descriptor)
    {
        setAutoDelete(true);
    }

    void run() override { m_server->handleConnection(m_descriptor); }

private:
    HttpServer *m_server;
    qintptr m_descriptor;
};

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
#endif

QString socketErrorText()
{
#ifdef _WIN32
    return QStringLiteral("WSA %1").arg(static_cast<int>(::WSAGetLastError()));
#else
    return QString::fromLocal8Bit(std::strerror(errno));
#endif
}

void closeNativeSocket(NativeSocket fd)
{
    if (fd == kInvalidSocket)
        return;
#ifdef _WIN32
    ::shutdown(fd, SD_BOTH);
    ::closesocket(fd);
#else
    ::shutdown(fd, SHUT_RDWR);
    ::close(fd);
#endif
}

/** 用原生 socket 建监听：accept 不依赖 Qt 事件循环，被系统暂停主循环时仍能接连接。 */
qintptr createListener(const QString &address, quint16 port, QString *error)
{
#ifdef _WIN32
    // 绕过 Qt 直接用原生 socket，Winsock 需要自己初始化。
    static bool wsaReady = false;
    if (!wsaReady) {
        WSADATA data;
        if (::WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            *error = QStringLiteral("Winsock 初始化失败：%1").arg(socketErrorText());
            return -1;
        }
        wsaReady = true;
    }
#endif
    const NativeSocket fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == kInvalidSocket) {
        *error = QStringLiteral("创建 socket 失败：%1").arg(socketErrorText());
        return -1;
    }
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse),
                 sizeof(reuse));

    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);

    const QString trimmed = address.trimmed();
    if (trimmed.isEmpty() || trimmed == QLatin1String("0.0.0.0")) {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        QHostAddress parsed;
        if (!parsed.setAddress(trimmed)
            || parsed.protocol() != QAbstractSocket::IPv4Protocol) {
            closeNativeSocket(fd);
            *error = QStringLiteral("监听地址不合法：%1").arg(address);
            return -1;
        }
        addr.sin_addr.s_addr = htonl(parsed.toIPv4Address());
    }

    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        const QString detail = socketErrorText();
        closeNativeSocket(fd);
        *error = QStringLiteral("HTTP 绑定 %1:%2 失败：%3").arg(address).arg(port).arg(detail);
        return -1;
    }
    if (::listen(fd, 64) != 0) {
        const QString detail = socketErrorText();
        closeNativeSocket(fd);
        *error = QStringLiteral("HTTP 监听失败：%1").arg(detail);
        return -1;
    }
    return static_cast<qintptr>(fd);
}

// ---------------------------------------------------------------------------
// Web 控制台 API
// ---------------------------------------------------------------------------

QJsonArray rootsJson(const NodeConfig &node)
{
    const QVector<WebRoot> roots = node.roots();
    QJsonArray array;
    for (int i = 0; i < roots.size(); ++i) {
        QJsonObject entry;
        entry.insert(QStringLiteral("index"), i);
        entry.insert(QStringLiteral("path"), roots.at(i).path);
        entry.insert(QStringLiteral("label"), roots.at(i).label);
        entry.insert(QStringLiteral("exists"), QFileInfo(roots.at(i).path).isDir());
        array.append(entry);
    }
    return array;
}

QJsonArray peersJson(const Discovery *discovery)
{
    QJsonArray array;
    if (!discovery)
        return array;
    for (const PeerInfo &peer : discovery->peers()) {
        QJsonObject entry;
        entry.insert(QStringLiteral("sn"), peer.sn);
        entry.insert(QStringLiteral("id"), peer.id);
        entry.insert(QStringLiteral("name"), peer.name);
        entry.insert(QStringLiteral("ip"), peer.ip);
        entry.insert(QStringLiteral("protoPort"), peer.protoPort);
        entry.insert(QStringLiteral("httpPort"), peer.httpPort);
        entry.insert(QStringLiteral("online"), peer.online);
        entry.insert(QStringLiteral("seed"), peer.seed);
        entry.insert(QStringLiteral("lastSeenMs"),
                     static_cast<double>(peer.lastSeenMs));
        entry.insert(QStringLiteral("joinedAt"), static_cast<double>(peer.joinedMs));
        entry.insert(QStringLiteral("startedAt"), static_cast<double>(peer.startedMs));
        entry.insert(QStringLiteral("webUrl"),
                     QStringLiteral("http://%1:%2/").arg(peer.ip).arg(peer.httpPort));
        array.append(entry);
    }
    return array;
}

/**
 * 种子列表（含时间戳与在线状态）：
 *   address  配置里的地址（host 或 host:port）
 *   joinedAt 对端加入集群时间、startedAt 对端启动时间（自动替换的排序依据）
 */
QJsonArray seedsJson(const Discovery *discovery, const NodeConfig &node)
{
    QStringList seeds = node.seeds();
    if (discovery) {
        for (const QString &seed : discovery->seeds()) {
            if (!seeds.contains(seed))
                seeds.append(seed);
        }
    }

    const QVector<PeerInfo> peers = discovery ? discovery->peers() : QVector<PeerInfo>();
    const quint16 discPort = discovery ? discovery->discoveryPort() : 9610;
    QJsonArray array;
    for (const QString &seed : seeds) {
        const PeerInfo *matched = nullptr;
        for (const PeerInfo &peer : peers) {
            if (Discovery::seedMatchesPeer(seed, peer, discPort)) {
                matched = &peer;
                break;
            }
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("address"), seed);
        entry.insert(QStringLiteral("known"), matched != nullptr);
        entry.insert(QStringLiteral("online"), matched ? matched->online : false);
        entry.insert(QStringLiteral("sn"), matched ? matched->sn : QString());
        entry.insert(QStringLiteral("name"), matched ? matched->name : QString());
        entry.insert(QStringLiteral("joinedAt"),
                     matched ? static_cast<double>(matched->joinedMs) : 0.0);
        entry.insert(QStringLiteral("startedAt"),
                     matched ? static_cast<double>(matched->startedMs) : 0.0);
        entry.insert(QStringLiteral("lastSeenMs"),
                     matched ? static_cast<double>(matched->lastSeenMs) : 0.0);
        array.append(entry);
    }
    return array;
}

bool readJsonBody(HttpResponseSink &socket, const HttpRequest &request, const QByteArray &pending,
                  QJsonObject *object, QString *error)
{
    if (request.contentLength < 0) {
        *error = QStringLiteral("缺少 Content-Length");
        return false;
    }
    if (request.contentLength > 1024 * 1024) {
        *error = QStringLiteral("请求体过大");
        return false;
    }
    QByteArray body = pending;
    while (body.size() < request.contentLength) {
        if (socket.bytesAvailable() <= 0 && !socket.waitForReadyRead(kIdleMs)) {
            *error = QStringLiteral("读取请求体超时");
            return false;
        }
        body += socket.readAll();
    }
    body.truncate(static_cast<int>(request.contentLength));

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        *error = QStringLiteral("JSON 解析失败：%1").arg(parseError.errorString());
        return false;
    }
    *object = document.object();
    return true;
}

QJsonObject okObject()
{
    QJsonObject object;
    object.insert(QStringLiteral("ok"), true);
    return object;
}

void handleApiState(HttpResponseSink &socket, const WebContext &ctx)
{
    QJsonObject node;
    node.insert(QStringLiteral("sn"), ctx.node->sn());
    node.insert(QStringLiteral("id"), ctx.node->nodeId());
    node.insert(QStringLiteral("name"), ctx.node->nodeName());
    node.insert(QStringLiteral("joinedAt"), static_cast<double>(ctx.node->joinedAt()));
    node.insert(QStringLiteral("startedAt"),
                ctx.discovery ? static_cast<double>(ctx.discovery->startedMs()) : 0.0);
    node.insert(QStringLiteral("seedVersion"), static_cast<double>(ctx.node->seedVersion()));

    QJsonObject ports;
    ports.insert(QStringLiteral("proto"), ctx.config->listenPort);
    ports.insert(QStringLiteral("http"), ctx.config->httpPort);
    ports.insert(QStringLiteral("discovery"), ctx.config->discoveryPort);

    QJsonObject object = okObject();
    object.insert(QStringLiteral("displayName"), QStringLiteral("文件服务器"));
    object.insert(QStringLiteral("node"), node);
    object.insert(QStringLiteral("ports"), ports);
    object.insert(QStringLiteral("roots"), rootsJson(*ctx.node));
    object.insert(QStringLiteral("activeRoot"), ctx.node->activeRoot());
    object.insert(QStringLiteral("peers"), peersJson(ctx.discovery));
    object.insert(QStringLiteral("seeds"), seedsJson(ctx.discovery, *ctx.node));
    object.insert(QStringLiteral("storeDir"), ctx.config->storeDir);
    object.insert(QStringLiteral("sdkGuid"),
                  SdkFileTransport::defaultLocalGuid());
    object.insert(QStringLiteral("discoveryEnabled"), ctx.config->discoveryEnabled);
    sendJson(socket, 200, object);
}

/** 以 SN 为核心索引的节点信息条目 */
QJsonObject nodeEntry(const NodeConfig &node, const ServerConfig &config, bool self)
{
    QJsonObject entry;
    entry.insert(QStringLiteral("sn"), node.sn());
    entry.insert(QStringLiteral("id"), node.nodeId());
    entry.insert(QStringLiteral("name"), node.nodeName());
    entry.insert(QStringLiteral("protoPort"), config.listenPort);
    entry.insert(QStringLiteral("httpPort"), config.httpPort);
    entry.insert(QStringLiteral("online"), true);
    entry.insert(QStringLiteral("self"), self);
    return entry;
}

/**
 * 节点查询接口（以 SN 为核心索引）：
 *   GET /api/nodes                 本机 + 全部已知终端
 *   GET /api/nodes?sn=FS-...       按 SN 精确查一个节点（本机或终端）
 */
void handleApiNodes(HttpResponseSink &socket, const WebContext &ctx, const QHash<QString, QString> &query)
{
    const QString wanted = query.value(QStringLiteral("sn")).trimmed();
    QJsonArray nodes;
    const QJsonObject self = nodeEntry(*ctx.node, *ctx.config, true);
    nodes.append(self);
    if (ctx.discovery) {
        for (const PeerInfo &peer : ctx.discovery->peers()) {
            QJsonObject entry;
            entry.insert(QStringLiteral("sn"), peer.sn);
            entry.insert(QStringLiteral("id"), peer.id);
            entry.insert(QStringLiteral("name"), peer.name);
            entry.insert(QStringLiteral("ip"), peer.ip);
            entry.insert(QStringLiteral("protoPort"), peer.protoPort);
            entry.insert(QStringLiteral("httpPort"), peer.httpPort);
            entry.insert(QStringLiteral("online"), peer.online);
            entry.insert(QStringLiteral("seed"), peer.seed);
            entry.insert(QStringLiteral("joinedAt"), static_cast<double>(peer.joinedMs));
            entry.insert(QStringLiteral("startedAt"), static_cast<double>(peer.startedMs));
            entry.insert(QStringLiteral("self"), false);
            nodes.append(entry);
        }
    }

    if (wanted.isEmpty()) {
        QJsonObject object = okObject();
        object.insert(QStringLiteral("self"), self);
        object.insert(QStringLiteral("nodes"), nodes);
        sendJson(socket, 200, object);
        return;
    }

    for (const QJsonValue &value : nodes) {
        const QJsonObject entry = value.toObject();
        if (entry.value(QStringLiteral("sn")).toString() == wanted) {
            QJsonObject object = okObject();
            object.insert(QStringLiteral("node"), entry);
            sendJson(socket, 200, object);
            return;
        }
    }
    sendError(socket, 404, QStringLiteral("未找到 SN 为 %1 的节点").arg(wanted));
}

/**
 * 修改节点名称（实时保存）：
 *   POST /api/node/name {"name":"..."}
 * 名称会被清洗（过滤非法字符），并与其它终端做重名校验；成功后立即落盘并更新广播心跳。
 */
void handleNodeRename(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    const QString raw = body.value(QStringLiteral("name")).toString();
    const QString sanitized = NodeConfig::sanitizeNodeName(raw);
    if (sanitized.isEmpty()) {
        QJsonObject object;
        object.insert(QStringLiteral("ok"), false);
        object.insert(QStringLiteral("error"), QStringLiteral("节点名称不能为空"));
        object.insert(QStringLiteral("name"), sanitized);
        sendJson(socket, 400, object);
        return;
    }

    QStringList taken;
    if (ctx.discovery) {
        for (const PeerInfo &peer : ctx.discovery->peers()) {
            if (!peer.name.isEmpty() && peer.id != ctx.node->nodeId())
                taken.append(peer.name);
        }
    }

    QString error;
    QString normalized;
    if (!ctx.node->setNodeName(sanitized, taken, &error, &normalized)) {
        QJsonObject object;
        object.insert(QStringLiteral("ok"), false);
        object.insert(QStringLiteral("error"), error);
        object.insert(QStringLiteral("name"), normalized);
        sendJson(socket, 409, object);
        return;
    }
    if (ctx.discovery)
        ctx.discovery->setNodeName(ctx.node->nodeName());

    QJsonObject object = okObject();
    object.insert(QStringLiteral("sn"), ctx.node->sn());
    object.insert(QStringLiteral("name"), ctx.node->nodeName());
    sendJson(socket, 200, object);
}

/** 目录清单（懒加载树的一层）；隐藏点文件与内部目录 */
void handleApiTree(HttpResponseSink &socket, const WebContext &ctx, const QHash<QString, QString> &query)
{
    const int root = query.value(QStringLiteral("root"), QStringLiteral("-1")).toInt();
    const int index = root >= 0 ? root : ctx.node->activeRoot();
    const QString rel = query.value(QStringLiteral("path"));

    QString abs;
    QString error;
    if (!ctx.node->resolve(index, rel, &abs, &error)) {
        sendError(socket, 400, error);
        return;
    }
    if (!QFileInfo(abs).isDir()) {
        sendError(socket, 400, QStringLiteral("不是目录：%1").arg(rel));
        return;
    }

    const QFileInfoList children =
        QDir(abs).entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot, QDir::DirsFirst
                                                                                  | QDir::Name
                                                                                  | QDir::IgnoreCase);
    QJsonArray entries;
    for (const QFileInfo &child : children) {
        const QString name = child.fileName();
        if (name.startsWith(QLatin1Char('.')))
            continue;
        QJsonObject entry;
        entry.insert(QStringLiteral("name"), name);
        entry.insert(QStringLiteral("dir"), child.isDir());
        entry.insert(QStringLiteral("size"), child.isDir() ? 0 : static_cast<double>(child.size()));
        entry.insert(QStringLiteral("mtime"), static_cast<double>(child.lastModified().toSecsSinceEpoch()));
        entries.append(entry);
    }

    QJsonObject object = okObject();
    object.insert(QStringLiteral("root"), index);
    object.insert(QStringLiteral("path"), rel.isEmpty() ? QStringLiteral(".") : rel);
    object.insert(QStringLiteral("entries"), entries);
    sendJson(socket, 200, object);
}

/** 以阻塞方式向对端 HTTP 发一个 GET，返回解析后的 JSON（同局域网，5 秒超时）。 */
bool peerGetJson(const PeerInfo &peer, const QByteArray &target, QJsonObject *out,
                 QString *error)
{
    if (peer.httpPort == 0) {
        *error = QStringLiteral("该终端未开启网页端口");
        return false;
    }
    QTcpSocket socket;
    socket.connectToHost(peer.ip, peer.httpPort);
    if (!socket.waitForConnected(5000)) {
        *error = QStringLiteral("连接对端网页端口失败：%1").arg(socket.errorString());
        return false;
    }
    QByteArray request;
    request += "GET " + target + " HTTP/1.1\r\n";
    request += "Host: " + peer.ip.toUtf8() + ':' + QByteArray::number(peer.httpPort) + "\r\n";
    request += "Connection: close\r\n\r\n";
    socket.write(request);
    socket.waitForBytesWritten(5000);

    QByteArray data;
    while (socket.state() == QAbstractSocket::ConnectedState) {
        if (!socket.waitForReadyRead(5000))
            break;
        data += socket.readAll();
        if (data.size() > 4 * 1024 * 1024)
            break;
    }
    data += socket.readAll();

    const int split = data.indexOf("\r\n\r\n");
    if (split < 0) {
        *error = QStringLiteral("对端响应不完整");
        return false;
    }
    QJsonParseError parse{};
    const QJsonDocument doc = QJsonDocument::fromJson(data.mid(split + 4), &parse);
    if (parse.error != QJsonParseError::NoError || !doc.isObject()) {
        *error = QStringLiteral("对端返回的不是 JSON：%1").arg(parse.errorString());
        return false;
    }
    *out = doc.object();
    if (out->value(QStringLiteral("ok")).toBool())
        return true;
    *error = out->value(QStringLiteral("error")).toString(QStringLiteral("对端返回失败"));
    return false;
}

/** 浏览对端当前根目录下的一层清单（浏览器有跨域限制，这里由本机代理转发）。 */
QJsonObject autostartStatusJson()
{
    const Autostart::Status status = Autostart::query(Autostart::defaultServiceName());
    QJsonObject object;
    object.insert(QStringLiteral("ok"), true);
    object.insert(QStringLiteral("supported"), status.supported);
    object.insert(QStringLiteral("installed"), status.installed);
    object.insert(QStringLiteral("running"), status.running);
    object.insert(QStringLiteral("serviceName"), status.serviceName);
    object.insert(QStringLiteral("detail"), status.detail);
    return object;
}

/** 按当前运行参数拼出注册自启动所需的命令行，等价于手动执行 --install-autostart */
QStringList autostartServiceArguments(const ServerConfig &config)
{
    QStringList args;
    args << QStringLiteral("--store-dir") << QDir(config.storeDir).absolutePath();
    args << QStringLiteral("--listen-port") << QString::number(config.listenPort);
    args << QStringLiteral("--http-port") << QString::number(config.httpPort);
    args << QStringLiteral("--discovery-port") << QString::number(config.discoveryPort);
    if (!config.nodeName.isEmpty())
        args << QStringLiteral("--node-name") << config.nodeName;
    for (const QString &peer : config.peers)
        args << QStringLiteral("--peer") << peer;
#ifdef Q_OS_WIN
    // 服务没有控制台：固定滚动日志，避免落到 System32 且日志丢失
    args << QStringLiteral("--log-file") << Autostart::defaultLogFile()
         << QStringLiteral("--log-max-size") << QStringLiteral("10485760")
         << QStringLiteral("--log-max-files") << QStringLiteral("5");
#endif
    return args;
}

void handleAutostartStatus(HttpResponseSink &socket)
{
    sendJson(socket, 200, autostartStatusJson());
}

void handleAutostartSet(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    const bool enable = body.value(QStringLiteral("enabled")).toBool();
    const QString serviceName = Autostart::defaultServiceName();
    QString message;
    const int code = enable
        ? Autostart::install(serviceName, autostartServiceArguments(*ctx.config), true, &message)
        : Autostart::uninstall(serviceName, &message);
    QJsonObject object = autostartStatusJson();
    object.insert(QStringLiteral("ok"), code == 0);
    object.insert(QStringLiteral("error"), message);
    object.insert(QStringLiteral("message"), message);
    sendJson(socket, 200, object);
}

void handlePeerTree(HttpResponseSink &socket, const WebContext &ctx,
                    const QHash<QString, QString> &query)
{
    const QString peerId = query.value(QStringLiteral("peerId"));
    const QString rel = query.value(QStringLiteral("path"));
    bool found = false;
    PeerInfo peer;
    if (ctx.discovery) {
        const QVector<PeerInfo> peers = ctx.discovery->peers();
        for (const PeerInfo &candidate : peers) {
            if (candidate.id == peerId) {
                peer = candidate;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        sendError(socket, 404, QStringLiteral("终端不在线或不存在"));
        return;
    }

    const QByteArray target =
        "/api/tree?path=" + QUrl::toPercentEncoding(rel.isEmpty() ? QStringLiteral(".") : rel);
    QJsonObject object;
    QString error;
    if (!peerGetJson(peer, target, &object, &error)) {
        sendError(socket, 502, error);
        return;
    }
    sendJson(socket, 200, object);
}

QByteArray mimeForSuffix(const QString &suffix)
{
    static const QHash<QString, QByteArray> table = {
        {QStringLiteral("txt"), "text/plain; charset=utf-8"},
        {QStringLiteral("md"), "text/markdown; charset=utf-8"},
        {QStringLiteral("log"), "text/plain; charset=utf-8"},
        {QStringLiteral("json"), "application/json; charset=utf-8"},
        {QStringLiteral("xml"), "application/xml; charset=utf-8"},
        {QStringLiteral("csv"), "text/csv; charset=utf-8"},
        {QStringLiteral("html"), "text/html; charset=utf-8"},
        {QStringLiteral("css"), "text/css; charset=utf-8"},
        {QStringLiteral("js"), "text/javascript; charset=utf-8"},
        {QStringLiteral("png"), "image/png"},
        {QStringLiteral("jpg"), "image/jpeg"},
        {QStringLiteral("jpeg"), "image/jpeg"},
        {QStringLiteral("gif"), "image/gif"},
        {QStringLiteral("bmp"), "image/bmp"},
        {QStringLiteral("webp"), "image/webp"},
        {QStringLiteral("svg"), "image/svg+xml"},
        {QStringLiteral("pdf"), "application/pdf"},
        {QStringLiteral("mp4"), "video/mp4"},
        {QStringLiteral("mp3"), "audio/mpeg"},
        {QStringLiteral("zip"), "application/zip"},
    };
    return table.value(suffix, QByteArrayLiteral("application/octet-stream"));
}

void handleApiPreview(HttpResponseSink &socket, const WebContext &ctx, const QHash<QString, QString> &query)
{
    const int root = query.value(QStringLiteral("root"), QStringLiteral("-1")).toInt();
    const int index = root >= 0 ? root : ctx.node->activeRoot();
    const QString rel = query.value(QStringLiteral("path"));

    QString abs;
    QString error;
    if (!ctx.node->resolve(index, rel, &abs, &error)) {
        sendError(socket, 400, error);
        return;
    }
    const QFileInfo info(abs);
    if (info.isDir()) {
        QJsonObject object = okObject();
        object.insert(QStringLiteral("kind"), QStringLiteral("dir"));
        sendJson(socket, 200, object);
        return;
    }
    if (!info.isFile()) {
        sendError(socket, 404, QStringLiteral("文件不存在：%1").arg(rel));
        return;
    }

    const QString suffix = info.suffix().toLower();
    static const QSet<QString> imageSuffixes = {QStringLiteral("png"), QStringLiteral("jpg"),
                                                QStringLiteral("jpeg"), QStringLiteral("gif"),
                                                QStringLiteral("bmp"), QStringLiteral("webp"),
                                                QStringLiteral("svg")};
    const qint64 kMaxText = 512 * 1024;

    QJsonObject object = okObject();
    object.insert(QStringLiteral("name"), info.fileName());
    object.insert(QStringLiteral("size"), static_cast<double>(info.size()));
    object.insert(QStringLiteral("mtime"), static_cast<double>(info.lastModified().toSecsSinceEpoch()));

    if (imageSuffixes.contains(suffix)) {
        object.insert(QStringLiteral("kind"), QStringLiteral("image"));
        object.insert(QStringLiteral("mime"), QString::fromLatin1(mimeForSuffix(suffix)));
        sendJson(socket, 200, object);
        return;
    }

    if (info.size() > 8 * 1024 * 1024) {
        object.insert(QStringLiteral("kind"), QStringLiteral("binary"));
        object.insert(QStringLiteral("reason"), QStringLiteral("文件过大，无法预览"));
        sendJson(socket, 200, object);
        return;
    }

    QFile file(abs);
    if (!file.open(QIODevice::ReadOnly)) {
        sendError(socket, 500, QStringLiteral("无法打开文件：%1").arg(file.errorString()));
        return;
    }
    const QByteArray head = file.read(4096);
    if (head.contains('\0')) {
        object.insert(QStringLiteral("kind"), QStringLiteral("binary"));
        sendJson(socket, 200, object);
        return;
    }
    file.seek(0);
    const QByteArray content = file.read(kMaxText);
    object.insert(QStringLiteral("kind"), QStringLiteral("text"));
    object.insert(QStringLiteral("text"), QString::fromUtf8(content));
    object.insert(QStringLiteral("truncated"), info.size() > kMaxText);
    sendJson(socket, 200, object);
}

void handleApiTransfers(HttpResponseSink &socket, const WebContext &ctx)
{
    QJsonObject object = okObject();
    object.insert(QStringLiteral("transfers"),
                  ctx.transfers ? ctx.transfers->snapshot() : QJsonArray());
    sendJson(socket, 200, object);
}

/**
 * 日志面板接口：GET /api/logs?since=<seq>&limit=<n>
 * since 省略或为负时返回最近 limit 条；否则只返回 seq > since 的增量。
 * 级别筛选与关键词搜索在前端完成，便于对已拉取的历史统一过滤。
 */
void handleApiLogs(HttpResponseSink &socket, const HttpRequest &request)
{
    const QHash<QString, QString> query = parseQuery(request.query);
    const qint64 since = query.value(QStringLiteral("since"), QStringLiteral("-1")).toLongLong();
    int limit = query.value(QStringLiteral("limit"), QStringLiteral("300")).toInt();
    if (limit <= 0 || limit > 5000)
        limit = 300;

    QVector<Log::Entry> entries =
        since < 0 ? Log::recent(0, limit) : Log::recent(since, 0);
    // 增量过大时只回最近 limit 条，避免一次塞爆页面
    if (entries.size() > limit)
        entries = entries.mid(entries.size() - limit);

    QJsonArray array;
    const QString datePrefix = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd "));
    for (const Log::Entry &entry : entries) {
        QJsonObject item = sc::logging::makeUnifiedLog(
            QStringLiteral("文件服务器"), QStringLiteral("file.log"), entry.level,
            entry.text, entry.scope, datePrefix + entry.ts);
        item.insert(QStringLiteral("seq"), static_cast<double>(entry.seq));
        item.insert(QStringLiteral("ts"), entry.ts);
        item.insert(QStringLiteral("level"), entry.level);
        item.insert(QStringLiteral("scope"), entry.scope);
        item.insert(QStringLiteral("msg"), entry.text);
        array.append(item);
    }

    QJsonObject object = okObject();
    object.insert(QStringLiteral("last"), static_cast<double>(Log::lastSeq()));
    object.insert(QStringLiteral("entries"), array);
    sendJson(socket, 200, object);
}

void handleFsMkdir(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    QString abs;
    QString error;
    const int root = body.value(QStringLiteral("root")).toInt(-1);
    if (!ctx.node->resolveForWrite(root, body.value(QStringLiteral("path")).toString(), &abs,
                                   &error)
        || !QDir().mkpath(abs)) {
        sendError(socket, 400, error.isEmpty() ? QStringLiteral("创建目录失败") : error);
        return;
    }
    sendJson(socket, 200, okObject());
}

void handleFsDelete(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    const int root = body.value(QStringLiteral("root")).toInt(-1);
    const QString rel = body.value(QStringLiteral("path")).toString();
    const bool recursive = body.value(QStringLiteral("recursive")).toBool(false);
    if (rel.trimmed().isEmpty() || rel == QLatin1String(".")) {
        sendError(socket, 400, QStringLiteral("不能删除根目录"));
        return;
    }
    QString abs;
    QString error;
    if (!ctx.node->resolve(root, rel, &abs, &error)) {
        sendError(socket, 400, error);
        return;
    }
    const QFileInfo info(abs);
    bool removed = false;
    if (info.isDir())
        removed = recursive ? QDir(abs).removeRecursively() : QDir().rmdir(abs);
    else
        removed = QFile::remove(abs);
    if (!removed) {
        sendError(socket, 500, QStringLiteral("删除失败（目录非空或没有权限）"));
        return;
    }
    if (ctx.config->index)
        ctx.config->index->remove(abs);
    sendJson(socket, 200, okObject());
}

void handleFsRename(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    const int root = body.value(QStringLiteral("root")).toInt(-1);
    const QString from = body.value(QStringLiteral("from")).toString();
    const QString to = body.value(QStringLiteral("to")).toString();
    if (from.trimmed().isEmpty() || to.trimmed().isEmpty()) {
        sendError(socket, 400, QStringLiteral("源路径与目标路径不能为空"));
        return;
    }
    QString absFrom;
    QString absTo;
    QString error;
    if (!ctx.node->resolve(root, from, &absFrom, &error)
        || !ctx.node->resolveForWrite(root, to, &absTo, &error)) {
        sendError(socket, 400, error);
        return;
    }
    const bool ok = QFileInfo(absFrom).isDir() ? QDir().rename(absFrom, absTo)
                                               : QFile::rename(absFrom, absTo);
    if (!ok) {
        sendError(socket, 500, QStringLiteral("重命名失败"));
        return;
    }
    if (ctx.config->index) {
        ctx.config->index->remove(absFrom);
        ctx.config->index->add(absTo);
    }
    sendJson(socket, 200, okObject());
}

void handleRootsAdd(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    QString error;
    if (!ctx.node->addRoot(body.value(QStringLiteral("path")).toString(),
                           body.value(QStringLiteral("label")).toString(), &error)) {
        sendError(socket, 400, error);
        return;
    }
    QJsonObject object = okObject();
    object.insert(QStringLiteral("roots"), rootsJson(*ctx.node));
    sendJson(socket, 200, object);
}

void handleRootsRemove(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    QString error;
    if (!ctx.node->removeRoot(body.value(QStringLiteral("index")).toInt(-1), &error)) {
        sendError(socket, 400, error);
        return;
    }
    QJsonObject object = okObject();
    object.insert(QStringLiteral("roots"), rootsJson(*ctx.node));
    sendJson(socket, 200, object);
}

void handleRootsActive(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    QString error;
    if (!ctx.node->setActiveRoot(body.value(QStringLiteral("index")).toInt(-1), &error)) {
        sendError(socket, 400, error);
        return;
    }
    sendJson(socket, 200, okObject());
}

void handlePeersAdd(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    QString host = body.value(QStringLiteral("host")).toString().trimmed();
    const int port = body.value(QStringLiteral("port")).toInt(0);
    if (host.isEmpty()) {
        sendError(socket, 400, QStringLiteral("请填写节点地址"));
        return;
    }
    if (port > 0)
        host += QLatin1Char(':') + QString::number(port);
    const QString spec = Discovery::normalizeSeed(host, ctx.config->discoveryPort);
    ctx.node->addSeed(spec);
    if (ctx.discovery)
        ctx.discovery->addSeed(spec);
    QJsonObject object = okObject();
    object.insert(QStringLiteral("seeds"), seedsJson(ctx.discovery, *ctx.node));
    sendJson(socket, 200, object);
}

void handlePeersRemove(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    const QString spec = body.value(QStringLiteral("host")).toString().trimmed();
    ctx.node->removeSeed(spec);
    if (ctx.discovery)
        ctx.discovery->removeSeed(spec);
    QJsonObject object = okObject();
    object.insert(QStringLiteral("seeds"), seedsJson(ctx.discovery, *ctx.node));
    sendJson(socket, 200, object);
}

/**
 * 解析云服务器地址覆写值：支持 "host"、"host:port"、"fs://host:port"。
 * 返回值表示是否解析出了有效地址；端口缺省时沿用 oldPort。
 */
bool parseCloudAddress(const QString &raw, QString *host, quint16 *port, QString *error)
{
    const QString text = raw.trimmed();
    if (text.isEmpty())
        return false;

    if (text.contains(QStringLiteral("://"))) {
        bool tls = true;
        QString parsedHost;
        quint16 parsedPort = 0;
        if (!CloudTransport::parseUrl(text, *port, &tls, &parsedHost, &parsedPort, error))
            return false;
        *host = parsedHost;
        *port = parsedPort;
        return true;
    }

    const int colon = text.lastIndexOf(QLatin1Char(':'));
    if (colon > 0 && text.count(QLatin1Char(':')) == 1) {
        bool ok = false;
        const int value = text.mid(colon + 1).toInt(&ok);
        if (!ok || value <= 0 || value > 65535) {
            if (error)
                *error = QStringLiteral("端口取值非法：%1").arg(text.mid(colon + 1));
            return false;
        }
        *host = text.left(colon).trimmed();
        *port = static_cast<quint16>(value);
        return !host->isEmpty();
    }

    *host = text;
    return true;
}

/** GET /api/cloud：云连接配置（脱敏）与 TCP/MQTT 双协议状态，绝不含 IP/端口 */
void handleCloudStatus(HttpResponseSink &socket, const WebContext &ctx)
{
    QJsonObject object = okObject();
    if (ctx.cloud) {
        object.insert(QStringLiteral("status"), ctx.cloud->statusJson());
        object.insert(QStringLiteral("config"), ctx.cloud->maskedSettings());
    } else {
        object.insert(QStringLiteral("status"), QJsonObject());
        object.insert(QStringLiteral("config"), CloudSettings().masked());
    }
    sendJson(socket, 200, object);
}

/**
 * POST /api/cloud/config：保存云连接配置并立即生效。
 *
 * 请求体只允许非敏感项（超时、心跳、重连、QoS、TLS 开关等）；
 * 地址与令牌是「只写不回显」字段（tcpAddress/mqttAddress/tcpToken），
 * 响应与后续 GET 都只返回「已配置 / 未配置」。
 */
void handleCloudConfig(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    if (!ctx.cloud) {
        sendError(socket, 503, QStringLiteral("云服务器连接未初始化"));
        return;
    }

    CloudSettings settings = ctx.cloud->settings();
    if (body.contains(QStringLiteral("enabled")))
        settings.enabled = body.value(QStringLiteral("enabled")).toBool();

    const QJsonObject tcp = body.value(QStringLiteral("tcp")).toObject();
    if (tcp.contains(QStringLiteral("enabled")))
        settings.tcp.enabled = tcp.value(QStringLiteral("enabled")).toBool();
    if (tcp.contains(QStringLiteral("tls")))
        settings.tcp.useTls = tcp.value(QStringLiteral("tls")).toBool();
    if (tcp.contains(QStringLiteral("insecure")))
        settings.tcp.insecure = tcp.value(QStringLiteral("insecure")).toBool();
    if (tcp.contains(QStringLiteral("connectTimeout")))
        settings.tcp.connectTimeoutSecs =
            qBound(1, tcp.value(QStringLiteral("connectTimeout")).toInt(), 3600);
    if (tcp.contains(QStringLiteral("heartbeat")))
        settings.tcp.heartbeatSecs =
            qBound(1, tcp.value(QStringLiteral("heartbeat")).toInt(), 3600);
    if (tcp.contains(QStringLiteral("retry")))
        settings.tcp.retryLimit = qBound(0, tcp.value(QStringLiteral("retry")).toInt(), 1000);
    if (tcp.contains(QStringLiteral("maxChannels")))
        settings.tcp.maxChannels =
            qBound(1, tcp.value(QStringLiteral("maxChannels")).toInt(), 64);
    if (tcp.contains(QStringLiteral("spoolDrain")))
        settings.tcp.spoolDrainSecs =
            qBound(0, tcp.value(QStringLiteral("spoolDrain")).toInt(), 3600);
    const QString tcpMode = tcp.value(QStringLiteral("mode")).toString().trimmed().toLower();
    if (tcpMode == QLatin1String("auto") || tcpMode == QLatin1String("relay")
        || tcpMode == QLatin1String("spool"))
        settings.tcp.mode = tcpMode;

    const QJsonObject mqtt = body.value(QStringLiteral("mqtt")).toObject();
    if (mqtt.contains(QStringLiteral("enabled")))
        settings.mqtt.enabled = mqtt.value(QStringLiteral("enabled")).toBool();
    if (mqtt.contains(QStringLiteral("tls")))
        settings.mqtt.useTls = mqtt.value(QStringLiteral("tls")).toBool();
    if (mqtt.contains(QStringLiteral("insecure")))
        settings.mqtt.insecure = mqtt.value(QStringLiteral("insecure")).toBool();
    if (mqtt.contains(QStringLiteral("qos")))
        settings.mqtt.qos = qBound(0, mqtt.value(QStringLiteral("qos")).toInt(), 1);
    if (mqtt.contains(QStringLiteral("keepAlive")))
        settings.mqtt.keepAliveSecs =
            qBound(5, mqtt.value(QStringLiteral("keepAlive")).toInt(), 3600);
    if (mqtt.contains(QStringLiteral("heartbeatSecs")))
        settings.mqtt.keepAliveSecs =
            qBound(5, mqtt.value(QStringLiteral("heartbeatSecs")).toInt(), 3600);
    if (mqtt.contains(QStringLiteral("minPublishInterval")))
        settings.mqtt.minPublishIntervalMs =
            qBound(0, mqtt.value(QStringLiteral("minPublishInterval")).toInt(), 60000);
    if (mqtt.contains(QStringLiteral("minPublishIntervalMs")))
        settings.mqtt.minPublishIntervalMs =
            qBound(0, mqtt.value(QStringLiteral("minPublishIntervalMs")).toInt(), 60000);
    if (mqtt.contains(QStringLiteral("maxPayload")))
        settings.mqtt.maxPayloadBytes =
            qBound(256, mqtt.value(QStringLiteral("maxPayload")).toInt(), 16 * 1024 * 1024);
    if (mqtt.contains(QStringLiteral("maxPayloadBytes")))
        settings.mqtt.maxPayloadBytes =
            qBound(256, mqtt.value(QStringLiteral("maxPayloadBytes")).toInt(), 16 * 1024 * 1024);
    if (mqtt.contains(QStringLiteral("maxQueue")))
        settings.mqtt.maxQueuedMessages =
            qBound(1, mqtt.value(QStringLiteral("maxQueue")).toInt(), 10000);
    if (mqtt.contains(QStringLiteral("maxQueuedMessages")))
        settings.mqtt.maxQueuedMessages =
            qBound(1, mqtt.value(QStringLiteral("maxQueuedMessages")).toInt(), 10000);
    if (mqtt.contains(QStringLiteral("connectTimeout")))
        settings.mqtt.connectTimeoutSecs =
            qBound(1, mqtt.value(QStringLiteral("connectTimeout")).toInt(), 300);
    if (mqtt.contains(QStringLiteral("publishTimeout")))
        settings.mqtt.publishTimeoutMs =
            qBound(500, mqtt.value(QStringLiteral("publishTimeout")).toInt(), 120000);
    if (mqtt.contains(QStringLiteral("reconnectMax")))
        settings.mqtt.reconnectMaxMs =
            qBound(1000, mqtt.value(QStringLiteral("reconnectMax")).toInt(), 600000);
    if (mqtt.contains(QStringLiteral("statusInterval")))
        settings.mqtt.statusIntervalSecs =
            qBound(5, mqtt.value(QStringLiteral("statusInterval")).toInt(), 3600);
    if (mqtt.contains(QStringLiteral("cleanSession")))
        settings.mqtt.cleanSession = mqtt.value(QStringLiteral("cleanSession")).toBool();
    if (mqtt.contains(QStringLiteral("clientId")))
        settings.mqtt.clientId =
            NodeConfig::sanitizeNodeName(mqtt.value(QStringLiteral("clientId")).toString());
    const QString prefix = mqtt.value(QStringLiteral("topicPrefix")).toString().trimmed();
    if (!prefix.isEmpty())
        settings.mqtt.topicPrefix = prefix;

    // 地址覆写：只在提交时写入，保存后不再回显
    QString addressError;
    const QString tcpAddress = body.value(QStringLiteral("tcpAddress")).toString().trimmed();
    if (!tcpAddress.isEmpty()) {
        QString host;
        quint16 port = settings.tcp.port;
        if (!parseCloudAddress(tcpAddress, &host, &port, &addressError)) {
            sendError(socket, 400,
                      addressError.isEmpty() ? QStringLiteral("TCP 地址非法") : addressError);
            return;
        }
        settings.tcp.host = host;
        settings.tcp.port = port;
        settings.tcp.spoolPort = static_cast<quint16>(port + 1);
        settings.tcp.enabled = true;
        settings.enabled = true;
    }
    const QString mqttAddress = body.value(QStringLiteral("mqttAddress")).toString().trimmed();
    if (!mqttAddress.isEmpty()) {
        QString host;
        quint16 port = settings.mqtt.port;
        if (!parseCloudAddress(mqttAddress, &host, &port, &addressError)) {
            sendError(socket, 400,
                      addressError.isEmpty() ? QStringLiteral("MQTT 地址非法") : addressError);
            return;
        }
        settings.mqtt.host = host;
        settings.mqtt.port = port;
        settings.mqtt.enabled = true;
        settings.enabled = true;
    }
    const QString tcpToken = body.value(QStringLiteral("tcpToken")).toString();
    if (!tcpToken.isEmpty())
        settings.tcp.token = tcpToken;
    const QString mqttUser = body.value(QStringLiteral("mqttUser")).toString();
    if (!mqttUser.isEmpty())
        settings.mqtt.username = mqttUser;
    const QString mqttPassword = body.value(QStringLiteral("mqttPassword")).toString();
    if (!mqttPassword.isEmpty())
        settings.mqtt.password = mqttPassword;

    QString saveError;
    if (!ctx.node->setCloudSettings(settings.toJson(), &saveError)) {
        sendError(socket, 500, saveError);
        return;
    }

    QString applyError;
    const bool applied = ctx.cloud->applyThreadSafe(settings, &applyError);

    QJsonObject object = okObject();
    object.insert(QStringLiteral("config"), ctx.cloud->maskedSettings());
    object.insert(QStringLiteral("status"), ctx.cloud->statusJson());
    object.insert(QStringLiteral("applied"), applied);
    if (!applyError.isEmpty())
        object.insert(QStringLiteral("applyError"), applyError);
    sendJson(socket, 200, object);
}

/** POST /api/cloud/action：connect / disconnect（立即生效） */
void handleCloudAction(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    if (!ctx.cloud) {
        sendError(socket, 503, QStringLiteral("云服务器连接未初始化"));
        return;
    }
    const QString action = body.value(QStringLiteral("action")).toString().trimmed().toLower();
    CloudSettings settings = ctx.cloud->settings();
    if (action == QLatin1String("connect")) {
        if (!settings.tcp.configured() && !settings.mqtt.configured()) {
            sendError(socket, 400, QStringLiteral("尚未配置云服务器地址"));
            return;
        }
        settings.enabled = true;
    } else if (action == QLatin1String("disconnect")) {
        settings.enabled = false;
    } else {
        sendError(socket, 400, QStringLiteral("action 只能是 connect / disconnect"));
        return;
    }

    QString saveError;
    if (!ctx.node->setCloudSettings(settings.toJson(), &saveError)) {
        sendError(socket, 500, saveError);
        return;
    }
    QString applyError;
    const bool applied = ctx.cloud->applyThreadSafe(settings, &applyError);

    QJsonObject object = okObject();
    object.insert(QStringLiteral("config"), ctx.cloud->maskedSettings());
    object.insert(QStringLiteral("status"), ctx.cloud->statusJson());
    object.insert(QStringLiteral("applied"), applied);
    if (!applyError.isEmpty())
        object.insert(QStringLiteral("applyError"), applyError);
    sendJson(socket, 200, object);
}

/** GET /api/dist：MQTT 文件分发状态（发起端任务 + 接收端进度），不含任何地址信息 */
void handleDistStatus(HttpResponseSink &socket, const WebContext &ctx)
{
    QJsonObject object = okObject();
    object.insert(QStringLiteral("dist"),
                  ctx.dist ? ctx.dist->statusJson() : QJsonObject());
    sendJson(socket, 200, object);
}

/**
 * POST /api/dist/start：以当前节点为源，向集群内所有其他节点批量分发文件（第 15 章）。
 * 请求体：{"paths":["a.txt","sub/b.txt"],"targets":["FS-.."]可选}
 * 任一文件超过 MQTT 单文件上限时自动改走云端暂存（响应 route=spool）。
 */
void handleDistStart(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    if (!ctx.dist) {
        sendError(socket, 503, QStringLiteral("文件分发未初始化"));
        return;
    }
    const QStringList paths = body.value(QStringLiteral("paths")).toVariant().toStringList();
    if (paths.isEmpty()) {
        sendError(socket, 400, QStringLiteral("paths 不能为空"));
        return;
    }
    const QStringList targets = body.value(QStringLiteral("targets")).toVariant().toStringList();
    QString taskId;
    QString error;
    const bool ok = ctx.dist->startThreadSafe(paths, targets, &taskId, &error);
    QJsonObject object = okObject();
    object.insert(QStringLiteral("ok"), ok);
    object.insert(QStringLiteral("taskId"), taskId);
    if (!error.isEmpty())
        object.insert(QStringLiteral("error"), error);
    const QJsonObject dist = ctx.dist->statusJson();
    object.insert(QStringLiteral("route"), dist.value(QStringLiteral("activeRoute")));
    object.insert(QStringLiteral("dist"), dist);
    sendJson(socket, ok ? 200 : 400, object);
}

/** POST /api/dist/cancel：取消当前分发任务（taskId 可选，空表示当前任务） */
void handleDistCancel(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    if (!ctx.dist) {
        sendError(socket, 503, QStringLiteral("文件分发未初始化"));
        return;
    }
    const QString taskId = body.value(QStringLiteral("taskId")).toString().trimmed();
    QString error;
    const bool ok = ctx.dist->cancelThreadSafe(taskId, &error);
    QJsonObject object = okObject();
    object.insert(QStringLiteral("ok"), ok);
    if (!error.isEmpty())
        object.insert(QStringLiteral("error"), error);
    object.insert(QStringLiteral("dist"), ctx.dist->statusJson());
    sendJson(socket, ok ? 200 : 400, object);
}

/**
 * 立即执行一次种子节点检查 / 替换：
 *   POST /api/seeds/auto {"force":true,"offlineSecs":8}
 * 返回替换摘要（候选排序、实际接替、同步结果），网页用浮动提示展示。
 */
void handleSeedsAuto(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    if (!ctx.seeds) {
        sendError(socket, 503, QStringLiteral("终端发现未启用，无法自动维护种子节点"));
        return;
    }
    const bool force = body.contains(QStringLiteral("force"))
                           ? body.value(QStringLiteral("force")).toBool()
                           : true;
    const int offlineSecs = body.value(QStringLiteral("offlineSecs")).toInt(0);
    const QJsonObject summary = ctx.seeds->evaluateOnce(force, offlineSecs);
    if (!summary.value(QStringLiteral("ok")).toBool()) {
        sendError(socket, 503,
                  summary.value(QStringLiteral("error"))
                      .toString(QStringLiteral("种子检查失败")));
        return;
    }
    QJsonObject object = summary;
    object.insert(QStringLiteral("seeds"), seedsJson(ctx.discovery, *ctx.node));
    sendJson(socket, 200, object);
}

/**
 * 接收其它节点同步过来的种子列表：
 *   POST /api/seeds/sync {"version":2,"by":"FS-...","seeds":["10.0.0.3:9610"]}
 * 版本大者生效；版本相同时按发起节点 SN 字典序仲裁，保证并发替换不分裂。
 */
void handleSeedsSync(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    const qint64 version = static_cast<qint64>(body.value(QStringLiteral("version")).toDouble());
    const QString by = body.value(QStringLiteral("by")).toString().trimmed();
    QStringList incoming;
    const QJsonArray incomingArray = body.value(QStringLiteral("seeds")).toArray();
    for (const QJsonValue &value : incomingArray) {
        const QString seed = value.toString().trimmed();
        if (!seed.isEmpty() && !incoming.contains(seed))
            incoming.append(seed);
    }
    if (version <= 0) {
        sendError(socket, 400, QStringLiteral("种子版本号不合法"));
        return;
    }

    const qint64 localVersion = ctx.node->seedVersion();
    const QString localBy = ctx.node->seedUpdatedBy();
    const QStringList localSeeds = ctx.node->seeds();
    bool adopt = false;
    QString reason;
    if (version > localVersion) {
        adopt = true;
        reason = QStringLiteral("版本更新");
    } else if (version == localVersion && incoming != localSeeds && !by.isEmpty()
               && (localBy.isEmpty() || by < localBy)) {
        adopt = true;
        reason = QStringLiteral("版本相同，按发起节点 SN 仲裁");
    }

    QJsonObject object = okObject();
    object.insert(QStringLiteral("applied"), false);
    if (adopt) {
        QString error;
        if (!ctx.node->setSeeds(incoming, version, by, &error, version == localVersion)) {
            sendError(socket, 500, error);
            return;
        }
        if (ctx.discovery)
            ctx.discovery->setSeeds(incoming);
        Log::info(Log::listenerScope(),
                  QStringLiteral("种子列表已更新：来自 %1 的 v%2（%3），共 %4 个种子")
                      .arg(by.isEmpty() ? QStringLiteral("未知节点") : by)
                      .arg(version)
                      .arg(reason)
                      .arg(incoming.size()));
        object.insert(QStringLiteral("applied"), true);
    }

    object.insert(QStringLiteral("version"), static_cast<double>(ctx.node->seedVersion()));
    object.insert(QStringLiteral("by"), ctx.node->seedUpdatedBy());
    QJsonArray current;
    for (const QString &seed : ctx.node->seeds())
        current.append(seed);
    object.insert(QStringLiteral("seeds"), current);
    sendJson(socket, 200, object);
}

void handleTransferCreate(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    if (!ctx.transfers) {
        sendError(socket, 500, QStringLiteral("传输管理器未启动"));
        return;
    }
    const QString action = body.value(QStringLiteral("action")).toString();
    const QString peerId = body.value(QStringLiteral("peerId")).toString();
    const QString peerSn = body.value(QStringLiteral("peerSn")).toString().trimmed();
    const int root = body.value(QStringLiteral("root")).toInt(-1);
    const QString rel = body.value(QStringLiteral("path")).toString();
    const QString remotePath = body.value(QStringLiteral("remotePath")).toString();

    PeerInfo target;
    bool found = false;
    if (ctx.discovery) {
        for (const PeerInfo &peer : ctx.discovery->peers()) {
            // 优先按节点 ID 关联；只给 SN 时按 SN 关联（SN 是节点的唯一身份标识）
            const bool idMatch = !peerId.isEmpty() && peer.id == peerId;
            const bool snMatch = !peerSn.isEmpty() && peer.sn == peerSn;
            if (idMatch || snMatch) {
                target = peer;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        sendError(socket, 404, QStringLiteral("终端不在列表中，请刷新后重试"));
        return;
    }

    const bool pullLike = action == QLatin1String("pull") || action == QLatin1String("pullDir");
    QString abs;
    QString error;
    const bool resolved = pullLike ? ctx.node->resolveForWrite(root, rel, &abs, &error)
                                   : ctx.node->resolve(root, rel, &abs, &error);
    if (!resolved) {
        sendError(socket, 400, error);
        return;
    }
    if (pullLike) {
        // 拉取目标可能还不存在：确保父目录存在
        const QFileInfo targetInfo(abs);
        if (!targetInfo.isDir() && !rel.endsWith(QLatin1Char('/')))
            QDir().mkpath(targetInfo.absolutePath());
    }
    if (remotePath.trimmed().isEmpty() && action != QLatin1String("push")
        && action != QLatin1String("pushDir") && action != QLatin1String("sync")
        && action != QLatin1String("pull")) {
        sendError(socket, 400, QStringLiteral("请填写对端路径"));
        return;
    }

    TransferRequest request;
    request.action = action;
    request.peerId = target.id;
    request.peerName = target.name;
    request.host = target.ip;
    request.port = target.protoPort;
    request.localPath = abs;
    request.remotePath = remotePath;
    request.deleteExtras = body.value(QStringLiteral("deleteExtras")).toBool(false);
    request.overwrite = body.value(QStringLiteral("overwrite")).toBool(false);

    const QString id = ctx.transfers->submit(request, &error);
    if (id.isEmpty()) {
        sendError(socket, 400, error);
        return;
    }
    QJsonObject object = okObject();
    object.insert(QStringLiteral("id"), id);
    sendJson(socket, 200, object);
}

void handleTransferCancel(HttpResponseSink &socket, const WebContext &ctx, const QJsonObject &body)
{
    if (!ctx.transfers || !ctx.transfers->cancel(body.value(QStringLiteral("id")).toString())) {
        sendError(socket, 400, QStringLiteral("任务不存在或已结束"));
        return;
    }
    sendJson(socket, 200, okObject());
}

/** 以附件或内联方式发送文件 */
void sendFileContent(HttpResponseSink &socket, const QFileInfo &info, bool inlineFile)
{
    QFile file(info.absoluteFilePath());
    if (!file.open(QIODevice::ReadOnly)) {
        sendError(socket, 500, QStringLiteral("无法打开文件：%1").arg(file.errorString()));
        return;
    }

    QByteArray asciiName = info.fileName().toLatin1();
    for (char &ch : asciiName) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c > 0x7E || ch == '"' || ch == '\\')
            ch = '_';
    }
    const QByteArray mime = mimeForSuffix(info.suffix().toLower());

    QByteArray head;
    head += "HTTP/1.1 200 OK\r\n";
    head += "Content-Type: " + mime + "\r\n";
    head += "Content-Length: " + QByteArray::number(file.size()) + "\r\n";
    head += "Content-Disposition: " + QByteArray(inlineFile ? "inline" : "attachment")
            + "; filename=\"" + asciiName + "\"; filename*=UTF-8''"
            + percentEncode(info.fileName().toUtf8()) + "\r\n";
    head += "Cache-Control: no-store\r\n";
    head += "Connection: close\r\n\r\n";
    sendRaw(socket, head);

    while (!file.atEnd()) {
        const QByteArray chunk = file.read(kChunk);
        if (chunk.isEmpty())
            break;
        sendRaw(socket, chunk);
    }
}

void handleRootDownload(HttpResponseSink &socket, const WebContext &ctx, const QHash<QString, QString> &query,
                        bool inlineFile)
{
    const int root = query.value(QStringLiteral("root"), QStringLiteral("-1")).toInt();
    const QString rel = query.value(QStringLiteral("path"));
    if (root < 0) {
        handleDownload(socket, *ctx.config, rel);
        return;
    }
    QString abs;
    QString error;
    if (!ctx.node->resolve(root, rel, &abs, &error)) {
        sendError(socket, 400, error);
        return;
    }
    const QFileInfo info(abs);
    if (!info.isFile()) {
        sendError(socket, 404, QStringLiteral("文件不存在：%1").arg(rel));
        return;
    }
    sendFileContent(socket, info, inlineFile);
}

} // namespace

HttpServer::HttpServer(const ServerConfig &config, QObject *parent)
    : QThread(parent), m_config(config)
{
    m_pool = new QThreadPool(this);
    // 浏览器会并发开预连接（含不发请求的空闲连接），线程数给足，避免被少数空连接挤占。
    m_pool->setMaxThreadCount(qMax(32, config.maxThreads * 2));
}

HttpServer::~HttpServer()
{
    stop();
}

bool HttpServer::start(QString *error)
{
    QString detail;
    const qintptr fd = createListener(m_config.listenAddress, m_config.httpPort, &detail);
    if (fd < 0) {
        if (error)
            *error = detail;
        return false;
    }
    {
        QMutexLocker locker(&m_mutex);
        m_listenFd = fd;
    }
    m_stop.storeRelease(0);

    QString nodeName = m_config.nodeName;
    if (nodeName.isEmpty())
        nodeName = QSysInfo::machineHostName();
    QString nodeError;
    if (!m_node.load(m_config.storeDir, nodeName, &nodeError))
        Log::warn(Log::listenerScope(), QStringLiteral("节点配置加载失败：%1").arg(nodeError));

    if (m_config.discoveryEnabled && m_config.discoveryPort != 0) {
        QStringList seeds = m_config.peers;
        for (const QString &seed : m_node.seeds()) {
            if (!seeds.contains(seed))
                seeds.append(seed);
        }
        m_discovery = new Discovery(m_node.nodeId(), m_node.sn(), m_node.nodeName(),
                                    m_config.listenPort, m_config.httpPort,
                                    m_config.discoveryPort, seeds, m_node.joinedAt());
        m_discovery->start();

        // 种子自动替换：独立线程周期检查，种子失效时按加入时间顺序接替并同步全集群
        m_seedMaintainer = new SeedMaintainer(&m_node, m_discovery);
        m_seedMaintainer->start();
    }
    m_transfers = new TransferManager(m_config);
    m_transfers->start();

    QThread::start();
    return true;
}

void HttpServer::stop()
{
    m_stop.storeRelease(1);
    qintptr fd = -1;
    {
        QMutexLocker locker(&m_mutex);
        fd = m_listenFd;
        m_listenFd = -1;
    }
    if (fd >= 0)
        closeNativeSocket(static_cast<NativeSocket>(fd));
    wait(3000);
    if (m_pool)
        m_pool->waitForDone(3000);

    if (m_transfers) {
        m_transfers->stop();
        delete m_transfers;
        m_transfers = nullptr;
    }
    if (m_seedMaintainer) {
        m_seedMaintainer->stop();
        delete m_seedMaintainer;
        m_seedMaintainer = nullptr;
    }
    if (m_discovery) {
        m_discovery->stop();
        delete m_discovery;
        m_discovery = nullptr;
    }
#if defined(SP_ENABLE_DROGON_WEB) && defined(__linux__)
    sc::web::DrogonQtBridge::shutdownAll();
#endif
}

void HttpServer::run()
{
    while (!m_stop.loadAcquire()) {
        qintptr fd = -1;
        {
            QMutexLocker locker(&m_mutex);
            fd = m_listenFd;
        }
        if (fd < 0)
            break;

        const NativeSocket client =
            ::accept(static_cast<NativeSocket>(fd), nullptr, nullptr);
        if (client == kInvalidSocket) {
            if (m_stop.loadAcquire())
                break;
            QThread::msleep(50);
            continue;
        }
        m_active.fetchAndAddOrdered(1);
        m_pool->start(new ConnectionTask(this, static_cast<qintptr>(client)));
    }
}

QString HttpServer::listenDescription() const
{
    return QStringLiteral("http://%1:%2/")
        .arg(m_config.listenAddress == QLatin1String("0.0.0.0")
                 ? QStringLiteral("*")
                 : m_config.listenAddress)
        .arg(m_config.httpPort);
}

void HttpServer::handleConnection(qintptr descriptor)
{
    struct ActiveGuard {
        QAtomicInteger<int> *counter;
        ~ActiveGuard() { counter->fetchAndAddOrdered(-1); }
    } guard{&m_active};

    QTcpSocket socket;
    if (!socket.setSocketDescriptor(descriptor, QAbstractSocket::ConnectedState,
                                   QIODevice::ReadWrite))
        return;
    socket.setSocketOption(QAbstractSocket::KeepAliveOption, 1);

    SocketSink sink(socket);
    QByteArray buffer;
    while (!buffer.contains("\r\n\r\n")) {
        if (buffer.size() > kHeaderLimit) {
            sendResponse(sink, 431, QByteArrayLiteral("text/plain; charset=utf-8"),
                         QByteArrayLiteral("请求头过大"));
            socket.disconnectFromHost();
            return;
        }
        if (socket.bytesAvailable() <= 0 && !socket.waitForReadyRead(kHeaderWaitMs))
            return;
        buffer += socket.readAll();
    }

    const int headEnd = buffer.indexOf("\r\n\r\n");
    const QByteArray head = buffer.left(headEnd);
    const QByteArray pending = buffer.mid(headEnd + 4);

    const QList<QByteArray> lines = head.split('\n');
    if (lines.isEmpty())
        return;
    const QList<QByteArray> firstLine = lines.first().trimmed().split(' ');
    if (firstLine.size() < 2)
        return;

    HttpRequest request;
    request.method = firstLine.at(0).trimmed().toUpper();

    const QString target = QString::fromUtf8(firstLine.at(1)).trimmed();
    const int question = target.indexOf(QLatin1Char('?'));
    request.path = question >= 0 ? target.left(question) : target;
    request.query = question >= 0 ? target.mid(question + 1) : QString();

    bool chunked = false;
    bool expectContinue = false;

    for (int i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        const int colon = line.indexOf(':');
        if (colon <= 0)
            continue;
        const QByteArray key = line.left(colon).trimmed().toLower();
        if (key == QByteArrayLiteral("content-length")) {
            bool okNumber = false;
            const qint64 value = line.mid(colon + 1).trimmed().toLongLong(&okNumber);
            if (okNumber && value >= 0)
                request.contentLength = value;
        } else if (key == QByteArrayLiteral("transfer-encoding")) {
            if (line.mid(colon + 1).toLower().contains("chunked"))
                chunked = true;
        } else if (key == QByteArrayLiteral("expect")) {
            if (line.mid(colon + 1).toLower().contains("100-continue"))
                expectContinue = true;
        }
    }

    // 每个请求的访问日志放到 debug 级：网页轮询频繁，info 级会把日志面板刷满
    Log::debug(Log::listenerScope(),
               QStringLiteral("[http] %1 %2 len=%3 chunked=%4 expect=%5")
                  .arg(QString::fromLatin1(request.method))
                  .arg(request.path)
                  .arg(request.contentLength)
                  .arg(chunked ? 1 : 0)
                  .arg(expectContinue ? 1 : 0));

    // 部分浏览器在上传前先发 Expect: 100-continue，不回 100 会白等到超时。
    if (expectContinue)
        sendRaw(sink, QByteArrayLiteral("HTTP/1.1 100 Continue\r\n\r\n"));

    dispatch(sink, request, pending);
    socket.disconnectFromHost();
    if (socket.state() != QAbstractSocket::UnconnectedState)
        socket.waitForDisconnected(5000);
}

void HttpServer::dispatch(HttpResponseSink &socket, const HttpRequest &request,
                          const QByteArray &pending)
{
    const WebContext ctx{&m_config, &m_node, m_discovery, m_seedMaintainer, m_transfers,
                         m_config.cloud, m_config.dist};
    const QHash<QString, QString> query = parseQuery(request.query);

    if (request.method == QByteArrayLiteral("GET")) {
        if (request.path == QLatin1String("/") || request.path == QLatin1String("/index.html")) {
            sendResponse(socket, 200, QByteArrayLiteral("text/html; charset=utf-8"),
                         QByteArray(kPageHtml));
        } else if (request.path == QLatin1String("/api/state")) {
            handleApiState(socket, ctx);
        } else if (request.path == QLatin1String("/api/nodes")
                   || request.path == QLatin1String("/api/node")) {
            handleApiNodes(socket, ctx, query);
        } else if (request.path == QLatin1String("/api/tree")) {
            handleApiTree(socket, ctx, query);
        } else if (request.path == QLatin1String("/api/autostart")) {
            handleAutostartStatus(socket);
        } else if (request.path == QLatin1String("/api/peer/tree")) {
            handlePeerTree(socket, ctx, query);
        } else if (request.path == QLatin1String("/api/preview")) {
            handleApiPreview(socket, ctx, query);
        } else if (request.path == QLatin1String("/api/upload/status")) {
            handleUploadStatus(socket, ctx, query);
        } else if (request.path == QLatin1String("/api/transfers")) {
            handleApiTransfers(socket, ctx);
        } else if (request.path == QLatin1String("/api/cloud")) {
            handleCloudStatus(socket, ctx);
        } else if (request.path == QLatin1String("/api/dist")) {
            handleDistStatus(socket, ctx);
        } else if (request.path == QLatin1String("/raw")) {
            handleRootDownload(socket, ctx, query, true);
        } else if (request.path == QLatin1String("/download")) {
            handleRootDownload(socket, ctx, query, false);
        } else if (request.path == QLatin1String("/api/list")) {
            handleList(socket, m_config, query.value(QStringLiteral("path")));
        } else {
            sendError(socket, 404, QStringLiteral("未知路径：%1").arg(request.path));
        }
    } else if (request.method == QByteArrayLiteral("POST")) {
        if (request.path == QLatin1String("/upload")) {
            handleUpload(socket, ctx, request, pending);
        } else if (request.path.startsWith(QLatin1String("/api/"))) {
            QJsonObject body;
            QString bodyError;
            if (!readJsonBody(socket, request, pending, &body, &bodyError)) {
                sendError(socket, 400, bodyError);
            } else if (request.path == QLatin1String("/api/fs/mkdir")) {
                handleFsMkdir(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/node/name")) {
                handleNodeRename(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/fs/delete")) {
                handleFsDelete(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/fs/rename")) {
                handleFsRename(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/roots/add")) {
                handleRootsAdd(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/roots/remove")) {
                handleRootsRemove(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/roots/active")) {
                handleRootsActive(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/peers/add")) {
                handlePeersAdd(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/peers/remove")) {
                handlePeersRemove(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/autostart")) {
                handleAutostartSet(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/seeds/auto")) {
                handleSeedsAuto(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/seeds/sync")) {
                handleSeedsSync(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/transfer")) {
                handleTransferCreate(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/transfer/cancel")) {
                handleTransferCancel(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/cloud/config")) {
                handleCloudConfig(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/cloud/action")) {
                handleCloudAction(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/dist/start")) {
                handleDistStart(socket, ctx, body);
            } else if (request.path == QLatin1String("/api/dist/cancel")) {
                handleDistCancel(socket, ctx, body);
            } else {
                sendError(socket, 404, QStringLiteral("未知路径：%1").arg(request.path));
            }
        } else {
            sendError(socket, 404, QStringLiteral("未知路径：%1").arg(request.path));
        }
    } else {
        sendError(socket, 405, QStringLiteral("不支持的方法：%1").arg(QString::fromLatin1(request.method)));
    }
}

#if defined(SP_ENABLE_DROGON_WEB) && defined(__linux__)
bool HttpServer::startDrogonUpgrade(quint16 port, const QString &host, QString *error)
{
    if (port == 0)
        return true;
    sc::web::DrogonQtBridge::Options options;
    options.port = port;
    options.host = host.isEmpty() ? "0.0.0.0" : host.toStdString();
    options.serverName = "file-server";
    options.timeoutMs = 30000;
    std::string bridgeError;
    const bool ok = sc::web::DrogonQtBridge::start(
        options, this,
        [this](const sc::web::WebRequest &webRequest) -> sc::web::WebResponse {
            HttpRequest request;
            request.method = QByteArray::fromStdString(webRequest.method);
            const QString target = QString::fromStdString(webRequest.path + webRequest.query);
            const int question = target.indexOf(QLatin1Char('?'));
            request.path = question >= 0 ? target.left(question) : target;
            request.query = question >= 0 ? target.mid(question + 1) : QString();
            const QByteArray body = QByteArray::fromStdString(webRequest.body);
            request.contentLength = body.size();

            BufferSink sink;
            sink.setPending(body);
            dispatch(sink, request, body);
            const QByteArray raw = sink.buffer();

            sc::web::WebResponse response;
            const int headEnd = raw.indexOf("\r\n\r\n");
            if (headEnd < 0) {
                response.status = 500;
                response.body = "invalid internal response";
                return response;
            }
            const QByteArray head = raw.left(headEnd);
            const QList<QByteArray> lines = head.split('\n');
            if (!lines.isEmpty()) {
                const QList<QByteArray> first = lines.first().trimmed().split(' ');
                if (first.size() >= 2)
                    response.status = first.at(1).toInt();
            }
            for (int i = 1; i < lines.size(); ++i) {
                const QByteArray line = lines.at(i).trimmed();
                const int colon = line.indexOf(':');
                if (colon <= 0)
                    continue;
                const QByteArray key = line.left(colon).trimmed().toLower();
                const QByteArray value = line.mid(colon + 1).trimmed();
                if (key == "content-type")
                    response.contentType = value.toStdString();
                else if (key == "content-disposition")
                    response.headers.push_back({"content-disposition", value.toStdString()});
            }
            response.body.assign(raw.constData() + headEnd + 4, raw.size() - headEnd - 4);
            return response;
        },
        &bridgeError);
    if (!ok && error)
        *error = QString::fromStdString(bridgeError);
    return ok;
}
#endif
