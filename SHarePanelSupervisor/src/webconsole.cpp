#include "webconsole.h"

#include "SharePanel/Logging/UnifiedLog.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QUrl>
#include <QUrlQuery>
#include <QTcpSocket>

#include <algorithm>

#include "supervisormanager.h"
#include "webconsole_html.h"

namespace spsup {
namespace {

constexpr qint64 kMaxHeaderBytes = 64 * 1024;
constexpr qint64 kMaxBodyBytes = 256 * 1024;
constexpr int kDefaultLogLimit = 80;
constexpr int kMaxLogLimit = 500;
constexpr qint64 kMaxTailBytes = 512 * 1024;

QStringList readTailLines(const QString& path, int maxLines) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return {};
    }
    if (file.size() > kMaxTailBytes) {
        file.seek(file.size() - kMaxTailBytes);
    }
    QStringList lines = QString::fromUtf8(file.readAll())
                            .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    if (lines.size() > maxLines) {
        lines = lines.mid(lines.size() - maxLines);
    }
    return lines;
}

QByteArray makeJson(int status, const QJsonObject& object) {
    Q_UNUSED(status);
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

const char* statusText(int status) {
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    default: return "Error";
    }
}

} // namespace

WebConsoleServer::WebConsoleServer(SupervisorManager* manager,
                                   std::function<bool()> reload,
                                   QObject* parent)
    : QObject(parent),
      manager_(manager),
      reload_(std::move(reload)),
      server_(this) {
    connect(&server_, &QTcpServer::newConnection, this,
            [this]() { onNewConnection(); });
}

bool WebConsoleServer::isAllowedPeer(const QHostAddress& address) {
    if (address.isLoopback() || address == QHostAddress::LocalHost ||
        address == QHostAddress::LocalHostIPv6) {
        return true;
    }
    QHostAddress ipv4 = address;
    if (ipv4.protocol() == QAbstractSocket::IPv6Protocol) {
        const quint32 mapped = ipv4.toIPv4Address();
        if (mapped == 0) {
            return false;
        }
        ipv4 = QHostAddress(mapped);
    }
    if (ipv4.protocol() != QAbstractSocket::IPv4Protocol) {
        return false;
    }
    const quint32 value = ipv4.toIPv4Address();
    const quint32 a = (value >> 24) & 0xFF;
    const quint32 b = (value >> 16) & 0xFF;
    return a == 10 || (a == 172 && b >= 16 && b <= 31) ||
           (a == 192 && b == 168);
}

bool WebConsoleServer::listen(const QString& host, quint16 port, QString* error) {
    if (server_.isListening()) {
        server_.close();
    }
    if (server_.listen(QHostAddress(host), port)) {
        return true;
    }
    if (error) {
        *error = server_.errorString();
    }
    return false;
}

QString WebConsoleServer::listenAddress() const {
    return server_.serverAddress().toString();
}

quint16 WebConsoleServer::listenPort() const {
    return server_.serverPort();
}

void WebConsoleServer::onNewConnection() {
    while (server_.hasPendingConnections()) {
        QTcpSocket* socket = server_.nextPendingConnection();
        if (!isAllowedPeer(socket->peerAddress())) {
            socket->disconnectFromHost();
            socket->deleteLater();
            continue;
        }
        ConnectionPtr connection(new Connection(socket));
        connections_.insert(socket, connection);
        connect(socket, &QTcpSocket::readyRead, this,
                [this, connection]() { onReadyRead(connection); });
        connect(socket, &QTcpSocket::disconnected, this, [this, socket]() {
            connections_.remove(socket);
            socket->deleteLater();
        });
    }
}

void WebConsoleServer::onReadyRead(const ConnectionPtr& connection) {
    if (connection->finished) {
        return;
    }
    connection->buffer += connection->socket->readAll();
    if (!connection->headersParsed) {
        const int end = connection->buffer.indexOf("\r\n\r\n");
        if (end < 0) {
            if (connection->buffer.size() > kMaxHeaderBytes) {
                sendError(connection, 413, QStringLiteral("headers too large"));
            }
            return;
        }
        const QByteArray headerBytes = connection->buffer.left(end);
        connection->buffer.remove(0, end + 4);
        const QList<QByteArray> lines = headerBytes.split('\n');
        if (!lines.isEmpty()) {
            const QList<QByteArray> request = lines.first().trimmed().split(' ');
            if (request.size() >= 2) {
                connection->method = QString::fromLatin1(request.first()).toUpper();
                connection->target = QString::fromLatin1(request.at(1));
            }
        }
        for (const QByteArray& line : lines) {
            const int colon = line.indexOf(':');
            if (colon <= 0) {
                continue;
            }
            if (line.left(colon).trimmed().compare("content-length", Qt::CaseInsensitive) == 0) {
                bool ok = false;
                connection->contentLength = line.mid(colon + 1).trimmed().toLongLong(&ok);
                if (!ok || connection->contentLength < 0) {
                    connection->contentLength = -1;
                }
            }
        }
        connection->headersParsed = true;
        if (connection->contentLength < 0 || connection->contentLength > kMaxBodyBytes) {
            sendError(connection, 413, QStringLiteral("body too large"));
            return;
        }
    }
    if (connection->contentLength > 0) {
        if (connection->buffer.size() < connection->contentLength) {
            return;
        }
        connection->requestBody = connection->buffer.left(
            static_cast<qsizetype>(connection->contentLength));
        connection->buffer.remove(0, static_cast<qsizetype>(connection->contentLength));
    }
    handleRequest(connection);
}

void WebConsoleServer::sendJson(const ConnectionPtr& connection,
                                int status, const QByteArray& json) {
    sendHtml(connection, status, json, QByteArrayLiteral("application/json; charset=utf-8"));
}

void WebConsoleServer::sendHtmlPage(const ConnectionPtr& connection, const QByteArray& html) {
    sendHtml(connection, 200, html, QByteArrayLiteral("text/html; charset=utf-8"));
}

void WebConsoleServer::sendError(const ConnectionPtr& connection,
                                 int status, const QString& error) {
    QJsonObject object;
    object.insert(QStringLiteral("ok"), false);
    object.insert(QStringLiteral("error"), error);
    sendJson(connection, status, makeJson(status, object));
}

void WebConsoleServer::sendHtml(const ConnectionPtr& connection,
                                int status, const QByteArray& body,
                                const QByteArray& contentType) {
    if (connection->finished) {
        return;
    }
    connection->finished = true;
    QByteArray response = "HTTP/1.1 " + QByteArray::number(status) + " " +
                          QByteArray(statusText(status)) + "\r\n";
    response += "Content-Type: " + contentType + "\r\n";
    response += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    response += "Cache-Control: no-store\r\n";
    response += "Connection: close\r\n\r\n";
    response += body;
    connection->socket->write(response);
    connection->socket->flush();
    connection->socket->disconnectFromHost();
}

void WebConsoleServer::handleRequest(const ConnectionPtr& connection) {
    const QUrl url(connection->target);
    const QString path = url.path();
    const QUrlQuery query(url);
    const QString& method = connection->method;

    if (method == QLatin1String("GET") &&
        (path == QLatin1String("/") || path == QLatin1String("/index.html"))) {
        sendHtmlPage(connection, webconsole::pageHtml());
        return;
    }
    if (method == QLatin1String("GET") &&
        (path == QLatin1String("/api/state") || path == QLatin1String("/api/status"))) {
        sendJson(connection, 200, handleState());
        return;
    }
    if (method == QLatin1String("POST") && path.startsWith(QLatin1String("/api/process/"))) {
        const QString action = path.mid(QStringLiteral("/api/process/").size());
        if (action != QLatin1String("start") && action != QLatin1String("stop") &&
            action != QLatin1String("shutdown") && action != QLatin1String("kill") &&
            action != QLatin1String("restart")) {
            sendError(connection, 404, QStringLiteral("unknown process action"));
            return;
        }
        const QByteArray answer = handleProcessAction(action, connection->requestBody);
        const QJsonObject object = QJsonDocument::fromJson(answer).object();
        sendJson(connection, object.value(QStringLiteral("ok")).toBool() ? 200 : 400, answer);
        return;
    }
    if (method == QLatin1String("POST") && path == QLatin1String("/api/ui/visibility")) {
        const QByteArray answer = handleUiVisibility(connection->requestBody);
        const QJsonObject object = QJsonDocument::fromJson(answer).object();
        sendJson(connection, object.value(QStringLiteral("ok")).toBool() ? 200 : 400, answer);
        return;
    }
    if (method == QLatin1String("POST") && path == QLatin1String("/api/reload")) {
        const QByteArray answer = handleReload();
        const QJsonObject object = QJsonDocument::fromJson(answer).object();
        sendJson(connection, object.value(QStringLiteral("ok")).toBool() ? 200 : 400, answer);
        return;
    }
    if (method == QLatin1String("GET") && path == QLatin1String("/api/health")) {
        QJsonObject object{{QStringLiteral("ok"), true},
                           {QStringLiteral("service"), QStringLiteral("sharepanel-supervisor-web")}};
        sendJson(connection, 200, makeJson(200, object));
        return;
    }
    sendError(connection, 404, QStringLiteral("not found"));
}

QByteArray WebConsoleServer::handleState() const {
    QJsonObject object = manager_->statusJson();
    object.insert(QStringLiteral("ok"), true);
    object.insert(QStringLiteral("service"), QStringLiteral("sharepanel-supervisor"));
    object.insert(QStringLiteral("displayName"), QStringLiteral("守护进程"));
    return makeJson(200, object);
}

QByteArray WebConsoleServer::handleLogs(const QString& queryString) const {
    const QUrlQuery query(queryString);
    const QString name = query.queryItemValue(QStringLiteral("name"));
    bool limitOk = false;
    int limit = query.queryItemValue(QStringLiteral("limit")).toInt(&limitOk);
    if (!limitOk || limit <= 0) {
        limit = kDefaultLogLimit;
    }
    limit = std::min(limit, kMaxLogLimit);

    QJsonObject object;
    object.insert(QStringLiteral("ok"), true);
    object.insert(QStringLiteral("format"), QStringLiteral("unified-log-v1"));
    object.insert(QStringLiteral("process"), name);
    object.insert(QStringLiteral("logs"), QJsonArray());
    if (!manager_->processNames().contains(name)) {
        object.insert(QStringLiteral("error"), QStringLiteral("unknown process"));
        return makeJson(200, object);
    }

    const QString dir = manager_->logDirectory();
    if (dir.isEmpty()) {
        return makeJson(200, object);
    }
    const QStringList sources = {
        QStringLiteral("%1.out.log").arg(name),
        QStringLiteral("%1.err.log").arg(name),
        QStringLiteral("%1.jsonl").arg(name),
    };
    QString displayName = name;
    for (const QJsonValue& item : manager_->statusJson()
                                      .value(QStringLiteral("processes")).toArray()) {
        const QJsonObject proc = item.toObject();
        if (proc.value(QStringLiteral("name")).toString() == name) {
            displayName = proc.value(QStringLiteral("displayName")).toString();
            if (displayName.isEmpty()) displayName = name;
            break;
        }
    }
    QJsonArray logs;
    for (const QString& source : sources) {
        for (const QString& line : readTailLines(QDir(dir).filePath(source), limit)) {
            QJsonObject entry = sc::logging::normalizeLogLine(line, displayName, name);
            entry.insert(QStringLiteral("source"), source);
            entry.insert(QStringLiteral("line"), line.trimmed());
            logs.append(entry);
        }
    }
    object.insert(QStringLiteral("logs"), logs);
    return makeJson(200, object);
}

QByteArray WebConsoleServer::handleProcessAction(const QString& action,
                                                 const QByteArray& body) {
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return makeJson(400, QJsonObject{{QStringLiteral("ok"), false},
                                         {QStringLiteral("error"), QStringLiteral("invalid JSON body")}});
    }
    const QString name = document.object().value(QStringLiteral("name")).toString();
    if (name.isEmpty() || !manager_->processNames().contains(name)) {
        return makeJson(400, QJsonObject{{QStringLiteral("ok"), false},
                                         {QStringLiteral("error"), QStringLiteral("unknown process '%1'").arg(name)}});
    }
    bool ok = false;
    if (action == QLatin1String("start")) {
        ok = manager_->startProcess(name);
    } else if (action == QLatin1String("stop") ||
               action == QLatin1String("shutdown")) {
        ok = manager_->shutdownProcess(name);
    } else if (action == QLatin1String("kill")) {
        ok = manager_->killProcess(name);
    } else if (action == QLatin1String("restart")) {
        ok = manager_->restartProcess(name);
    }
    return makeJson(ok ? 200 : 400,
                    QJsonObject{{QStringLiteral("ok"), ok},
                                {QStringLiteral("command"), action},
                                {QStringLiteral("name"), name}});
}

QByteArray WebConsoleServer::handleUiVisibility(const QByteArray& body) {
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return makeJson(400, QJsonObject{{QStringLiteral("ok"), false},
                                         {QStringLiteral("error"), QStringLiteral("invalid JSON body")}});
    }
    const QJsonObject object = document.object();
    const QJsonValue visibleValue = object.value(QStringLiteral("visible"));
    if (!visibleValue.isBool()) {
        return makeJson(400, QJsonObject{{QStringLiteral("ok"), false},
                                         {QStringLiteral("error"), QStringLiteral("visible must be boolean")}});
    }
    const bool visible = visibleValue.toBool();
    const QString name = object.value(QStringLiteral("name")).toString();
    int count = 0;
    if (!name.isEmpty()) {
        if (!manager_->processNames().contains(name)) {
            return makeJson(400, QJsonObject{{QStringLiteral("ok"), false},
                                             {QStringLiteral("error"), QStringLiteral("unknown process '%1'").arg(name)}});
        }
        if (!manager_->setUiVisible(name, visible)) {
            return makeJson(400, QJsonObject{{QStringLiteral("ok"), false},
                                             {QStringLiteral("error"), QStringLiteral("set UI visibility failed")}});
        }
        count = 1;
    } else {
        count = manager_->setAllUiVisible(visible);
    }
    return makeJson(200, QJsonObject{{QStringLiteral("ok"), true},
                                     {QStringLiteral("visible"), visible},
                                     {QStringLiteral("name"), name},
                                     {QStringLiteral("commandCount"), count}});
}

QByteArray WebConsoleServer::handleReload() {
    if (!reload_) {
        return makeJson(400, QJsonObject{{QStringLiteral("ok"), false},
                                         {QStringLiteral("error"), QStringLiteral("reload unavailable")}});
    }
    const bool ok = reload_();
    return makeJson(ok ? 200 : 400,
                    QJsonObject{{QStringLiteral("ok"), ok},
                                {QStringLiteral("command"), QStringLiteral("reload")}});
}

} // namespace spsup
