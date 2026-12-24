#include "apps/player-management-ui/management_web_proxy.h"

#include <QByteArray>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>
#include <QWebSocketServer>

#include <cstdio>

#include "control/MonitorWeb.h"

namespace spgs::ui {

namespace {

constexpr qint64 kMaxRequestBody = 256 * 1024 * 1024;

QList<QByteArray> splitHeaderLines(const QByteArray& data)
{
    QList<QByteArray> lines = data.split('\n');
    for (QByteArray& line : lines) {
        if (line.endsWith('\r')) {
            line.chop(1);
        }
    }
    return lines;
}

QByteArray statusLine(int code)
{
    switch (code) {
    case 200: return "200 OK";
    case 400: return "400 Bad Request";
    case 404: return "404 Not Found";
    case 502: return "502 Bad Gateway";
    default: return QByteArray::number(code) + " Status";
    }
}

} // namespace

ManagementWebProxy::ManagementWebProxy(const QString& upstreamHost,
                                       quint16 upstreamPort,
                                       quint16 httpPort,
                                       quint16 wsPort,
                                       QObject* parent)
    : QObject(parent), upstreamHost_(upstreamHost), upstreamPort_(upstreamPort),
      port_(httpPort), wsPort_(wsPort)
{
}

ManagementWebProxy::~ManagementWebProxy()
{
    stop();
}

bool ManagementWebProxy::start(QString* error)
{
    net_ = new QNetworkAccessManager(this);
    httpServer_ = new QTcpServer(this);
    QObject::connect(httpServer_, &QTcpServer::newConnection, this,
                     [this]() { onNewConnection(); });
    if (!httpServer_->listen(QHostAddress::Any, port_)) {
        if (error) *error = httpServer_->errorString();
        httpServer_->deleteLater();
        httpServer_ = nullptr;
        return false;
    }
    port_ = httpServer_->serverPort();

    wsServer_ = new QWebSocketServer(QStringLiteral("SharePanelManagementUI"),
                                     QWebSocketServer::NonSecureMode, this);
    QObject::connect(wsServer_, &QWebSocketServer::newConnection, this,
                     [this]() { onWsNewConnection(); });
    const quint16 wsPort = wsPort_ ? wsPort_ : static_cast<quint16>(port_ + 1);
    if (!wsServer_->listen(QHostAddress::Any, wsPort)) {
        if (error) *error = wsServer_->errorString();
        wsServer_->deleteLater();
        wsServer_ = nullptr;
    } else {
        wsPort_ = wsServer_->serverPort();
    }

    tick_ = new QTimer(this);
    QObject::connect(tick_, &QTimer::timeout, this,
                     [this]() { broadcastTick(); });
    tick_->start(1000);

    std::printf("[player-ui] web=http://127.0.0.1:%u/ ws=%u upstream=%s:%u\n",
                static_cast<unsigned>(port_), static_cast<unsigned>(wsPort_),
                upstreamHost_.toUtf8().constData(),
                static_cast<unsigned>(upstreamPort_));
    std::fflush(stdout);
    return true;
}

void ManagementWebProxy::stop()
{
    if (tick_) {
        tick_->stop();
        tick_->deleteLater();
        tick_ = nullptr;
    }
    for (QTcpSocket* socket : buffers_.keys()) {
        socket->disconnectFromHost();
    }
    buffers_.clear();
    for (QNetworkReply* reply : pending_.keys()) {
        reply->abort();
    }
    pending_.clear();
    if (httpServer_) {
        httpServer_->close();
        httpServer_->deleteLater();
        httpServer_ = nullptr;
    }
    for (QWebSocket* client : wsClients_) {
        client->close();
    }
    wsClients_.clear();
    if (wsServer_) {
        wsServer_->close();
        wsServer_->deleteLater();
        wsServer_ = nullptr;
    }
}

void ManagementWebProxy::onNewConnection()
{
    while (httpServer_->hasPendingConnections()) {
        auto* socket = httpServer_->nextPendingConnection();
            if (!control::isAllowedMonitorPeer(socket->peerAddress())) {
            respond(socket, "403 Forbidden", "text/plain", "private network only");
            socket->disconnectFromHost();
            socket->deleteLater();
            continue;
        }
        buffers_.insert(socket, QByteArray());
        QObject::connect(socket, &QTcpSocket::readyRead, this,
                         [this, socket]() { onReadyRead(socket); });
        QObject::connect(socket, &QTcpSocket::disconnected, this,
                         [this, socket]() {
                             buffers_.remove(socket);
                             socket->deleteLater();
                         });
    }
}

void ManagementWebProxy::onReadyRead(QTcpSocket* socket)
{
    if (!buffers_.contains(socket)) {
        return;
    }
    QByteArray& buffer = buffers_[socket];
    if (buffer.size() > kMaxRequestBody) {
        respond(socket, "413 Payload Too Large", "text/plain", "request too large");
        socket->disconnectFromHost();
        return;
    }
    buffer += socket->readAll();
    const int headerEnd = buffer.indexOf(QByteArrayLiteral("\r\n\r\n"));
    if (headerEnd < 0) {
        return;
    }
    const QByteArray headerPart = buffer.left(headerEnd);
    const QList<QByteArray> lines = splitHeaderLines(headerPart);
    qint64 contentLength = 0;
    for (int i = 1; i < lines.size(); ++i) {
        const int colon = lines.at(i).indexOf(':');
        if (colon <= 0) {
            continue;
        }
        if (lines.at(i).left(colon).trimmed().compare("Content-Length", Qt::CaseInsensitive) == 0) {
            contentLength = lines.at(i).mid(colon + 1).trimmed().toLongLong();
            break;
        }
    }
    if (contentLength < 0 || contentLength > kMaxRequestBody) {
        respond(socket, "400 Bad Request", "text/plain", "invalid content length");
        socket->disconnectFromHost();
        return;
    }
    const qint64 total = headerEnd + 4 + contentLength;
    if (buffer.size() < total) {
        return;
    }
    const QByteArray raw = buffer.left(static_cast<int>(total));
    buffers_.remove(socket);
    handleRequest(socket, raw);
}

void ManagementWebProxy::handleRequest(QTcpSocket* socket, const QByteArray& raw)
{
    const int lineEnd = raw.indexOf(QByteArrayLiteral("\r\n"));
    if (lineEnd <= 0) {
        respond(socket, "400 Bad Request", "text/plain", "bad request line");
        socket->disconnectFromHost();
        return;
    }
    const QList<QByteArray> parts = raw.left(lineEnd).split(' ');
    if (parts.size() < 2) {
        respond(socket, "400 Bad Request", "text/plain", "bad request line");
        socket->disconnectFromHost();
        return;
    }
    const QString method = QString::fromLatin1(parts.at(0)).toUpper();
    const QString target = QString::fromUtf8(parts.at(1));
    const QUrl parsed(target);
    const QString path = parsed.path();
    const bool rootHtml = method == QStringLiteral("GET") &&
                          (path == QStringLiteral("/") ||
                           path == QStringLiteral("/index.html"));
    if (!rootHtml && !path.startsWith(QStringLiteral("/api/"))) {
        respond(socket, "404 Not Found", "text/plain", "not found");
        socket->disconnectFromHost();
        return;
    }

    const int headerEnd = raw.indexOf(QByteArrayLiteral("\r\n\r\n"));
    const QList<QByteArray> headers = splitHeaderLines(
        raw.mid(lineEnd + 2, headerEnd - lineEnd - 2));
    QByteArray contentType;
    for (const QByteArray& line : headers) {
        const int colon = line.indexOf(':');
        if (colon > 0 &&
            line.left(colon).trimmed().compare("Content-Type", Qt::CaseInsensitive) == 0) {
            contentType = line.mid(colon + 1).trimmed();
            break;
        }
    }
    const QByteArray body = raw.mid(headerEnd + 4);
    forward(socket, method, target, body, contentType, rootHtml);
}

void ManagementWebProxy::forward(QTcpSocket* socket, const QString& method,
                                 const QString& target, const QByteArray& body,
                                 const QByteArray& contentType, bool rootHtml)
{
    const QUrl url(QStringLiteral("http://%1:%2%3")
                       .arg(upstreamHost_)
                       .arg(static_cast<unsigned>(upstreamPort_))
                       .arg(target));
    QNetworkRequest request(url);
    if (!contentType.isEmpty()) {
        request.setRawHeader("Content-Type", contentType);
    }
    QNetworkReply* reply = method == QStringLiteral("POST")
        ? net_->post(request, body)
        : net_->get(request);
    reply->setProperty("rootHtml", rootHtml);
    pending_.insert(reply, socket);
    QObject::connect(reply, &QNetworkReply::finished, this,
                     [this, reply]() { onUpstreamFinished(reply); });
    ++requestCount_;
}

void ManagementWebProxy::onUpstreamFinished(QNetworkReply* reply)
{
    if (!reply) {
        return;
    }
    reply->deleteLater();
    QTcpSocket* socket = pending_.take(reply);
    if (!socket || socket->state() != QAbstractSocket::ConnectedState) {
        return;
    }
    const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    // Qt reports HTTP 4xx/5xx as QNetworkReply errors too; relay the upstream
    // status (e.g. 404 for disabled /api/logs) instead of masking it as 502.
    if (reply->error() != QNetworkReply::NoError && code <= 0) {
        QJsonObject errorObject;
        errorObject.insert(QStringLiteral("ok"), false);
        errorObject.insert(QStringLiteral("error"),
                           QStringLiteral("upstream unavailable: %1")
                               .arg(reply->errorString()));
        const QByteArray error = QJsonDocument(errorObject)
                                     .toJson(QJsonDocument::Compact);
        respond(socket, "502 Bad Gateway", "application/json", error);
        socket->disconnectFromHost();
        return;
    }
    QByteArray body = reply->readAll();
    QByteArray ctype = reply->header(QNetworkRequest::ContentTypeHeader).toByteArray();
    if (ctype.isEmpty()) {
        ctype = "application/octet-stream";
    }
    if (reply->property("rootHtml").toBool()) {
        QString html = QString::fromUtf8(body);
        const QRegularExpression re(
            QStringLiteral("location\\.hostname\\+':'\\+\\d+\\+'/ws/monitor'"));
        html.replace(re, QStringLiteral("location.hostname+':'+%1+'/ws/monitor'")
                             .arg(static_cast<unsigned>(wsPort_)));
        body = html.toUtf8();
        ctype = "text/html; charset=utf-8";
    }
    respond(socket, statusLine(code > 0 ? code : 200), ctype, body);
    socket->disconnectFromHost();
}

void ManagementWebProxy::respond(QTcpSocket* socket, const QByteArray& status,
                                 const QByteArray& contentType,
                                 const QByteArray& body)
{
    QByteArray out = "HTTP/1.1 " + status + "\r\n";
    out += "Content-Type: " + contentType + "\r\n";
    out += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    out += "Cache-Control: no-store\r\n";
    out += "Connection: close\r\n\r\n";
    out += body;
    socket->write(out);
    socket->flush();
}

void ManagementWebProxy::onWsNewConnection()
{
    if (!wsServer_) {
        return;
    }
    while (wsServer_->hasPendingConnections()) {
        auto* client = wsServer_->nextPendingConnection();
        if (!control::isAllowedMonitorPeer(client->peerAddress())) {
            client->close();
            client->deleteLater();
            continue;
        }
        wsClients_.append(client);
        QObject::connect(client, &QWebSocket::disconnected, this,
                         [this, client]() {
                             wsClients_.removeAll(client);
                             client->deleteLater();
                         });
    }
}

void ManagementWebProxy::broadcastTick()
{
    if (wsClients_.isEmpty()) {
        return;
    }
    QJsonObject tickObject;
    tickObject.insert(QStringLiteral("kind"), QStringLiteral("monitor.tick"));
    const QByteArray message = QJsonDocument(tickObject)
                                   .toJson(QJsonDocument::Compact);
    for (QWebSocket* client : wsClients_) {
        client->sendTextMessage(QString::fromUtf8(message));
    }
}

} // namespace spgs::ui
