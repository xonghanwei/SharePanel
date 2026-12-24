#pragma once

#include "SharePanel/GroupServerBase/GroupServerIdentity.h"
#include "SharePanel/GroupServerBase/GroupServerLogBase.h"

#include <QAbstractSocket>
#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QVector>
#include <QWebSocket>
#include <QWebSocketServer>

#include <cstdio>

#if defined(SHAREPANEL_ENABLE_DROGON_WEB) && defined(__linux__)
#define SHAREPANEL_GROUPWEB_DROGON 1
#include "SharePanel/Web/DrogonQtBridge.h"
#include <iostream>
#endif

namespace sc::groupserver {

struct GroupServerHttpRequest {
    QByteArray method;
    QString path;
    QUrlQuery query;
    QByteArray body;
    QByteArray rangeHeader; // raw Range header for HTTP media streaming
};

struct GroupServerHttpResponse {
    int status = 200;
    QByteArray reason;
    QByteArray contentType = "application/json; charset=utf-8";
    QByteArray body;
    QByteArray extraHeaders; // CRLF-terminated extra response headers
};

// Shared HTTP + WebSocket management console transport for the three group
// server identities. Identity-specific pages, APIs and tick payloads are
// supplied by derived classes.
class GroupServerWebBase : public QObject {
public:
    GroupServerWebBase(GroupServerIdentity identity,
                       const QString& serverName,
                       const QHostAddress& host,
                       quint16 port,
                       quint16 wsPort,
                       qint64 maxRequestBody,
                       QObject* parent = nullptr)
        : QObject(parent), identity_(identity), serverName_(serverName),
          host_(host), port_(port), wsPort_(wsPort),
          maxRequestBody_(maxRequestBody),
          wsServer_(serverName, QWebSocketServer::NonSecureMode, this) {}

    ~GroupServerWebBase() override { stop(); }

    GroupServerWebBase(const GroupServerWebBase&) = delete;
    GroupServerWebBase& operator=(const GroupServerWebBase&) = delete;

    bool start(QString* error = nullptr) {
        if (!enabled()) return true;
        const quint16 httpPort = port_;
        const quint16 requestedWsPort = wsPort_ ? wsPort_
                                                : static_cast<quint16>(port_ + 1);
        connect(&httpServer_, &QTcpServer::newConnection, this,
                [this]() { onNewConnection(); });
        if (!httpServer_.listen(host_, httpPort)) {
            if (error) *error = httpServer_.errorString();
            return false;
        }
        port_ = httpServer_.serverPort();

        connect(&wsServer_, &QWebSocketServer::newConnection, this,
                [this]() { onWsNewConnection(); });
        if (!wsServer_.listen(host_, requestedWsPort)) {
            if (error) *error = wsServer_.errorString();
            httpServer_.close();
            return false;
        }
        wsPort_ = wsServer_.serverPort();

        ticker_ = new QTimer(this);
        connect(ticker_, &QTimer::timeout, this,
                [this]() { broadcastTick(); });
        ticker_->start(1000);
        onStarted();
#ifdef SHAREPANEL_GROUPWEB_DROGON
        if (drogonUpgradePort_ != 0 && !startDrogonUpgrade(error)) {
            stop();
            return false;
        }
#endif
        return true;
    }

    void stop() {
#ifdef SHAREPANEL_GROUPWEB_DROGON
        sc::web::DrogonQtBridge::shutdownAll();
#endif
        for (QWebSocket* client : wsClients_) {
            client->close();
        }
        wsClients_.clear();
        wsServer_.close();
        for (QTcpSocket* socket : buffers_.keys()) {
            socket->disconnect();
            socket->close();
        }
        buffers_.clear();
        httpServer_.close();
        if (ticker_) {
            ticker_->stop();
            ticker_->deleteLater();
            ticker_ = nullptr;
        }
        onStopped();
    }

    quint16 port() const noexcept { return port_; }
    quint16 wsPort() const noexcept { return wsPort_; }
    int requestCount() const noexcept { return requestCount_; }
    GroupServerIdentity identity() const noexcept { return identity_; }
    QString identityName() const { return sc::groupserver::identityName(identity_); }

    // Optional Drogon parallel Web + WS endpoint (0 disables, full rollback).
    void setDrogonUpgrade(quint16 port,
                          const QString& host = QStringLiteral("0.0.0.0")) {
        drogonUpgradePort_ = port;
        drogonUpgradeHost_ = host;
    }
    quint16 drogonUpgradePort() const noexcept { return drogonUpgradePort_; }

    // Allow loopback and RFC1918 private peers, including IPv4-mapped IPv6
    // addresses produced by dual-stack listeners on Linux.
    static bool isAllowedManagementPeer(const QHostAddress& address) {
        if (address.isLoopback() || address == QHostAddress::LocalHost ||
            address == QHostAddress::LocalHostIPv6) {
            return true;
        }
        QHostAddress ipv4 = address;
        if (ipv4.protocol() == QAbstractSocket::IPv6Protocol) {
            const quint32 mapped = ipv4.toIPv4Address();
            if (mapped == 0) return false;
            ipv4 = QHostAddress(mapped);
        }
        if (ipv4.protocol() != QAbstractSocket::IPv4Protocol) return false;
        const quint32 value = ipv4.toIPv4Address();
        const quint32 a = (value >> 24) & 0xFF;
        const quint32 b = (value >> 16) & 0xFF;
        return a == 10 || (a == 172 && b >= 16 && b <= 31) ||
               (a == 192 && b == 168);
    }

protected:
    virtual bool enabled() const { return true; }
    virtual GroupServerHttpResponse handleRequest(const GroupServerHttpRequest& request) = 0;
    virtual QByteArray tickMessage() {
        QJsonObject tick;
        tick.insert(QStringLiteral("kind"), QStringLiteral("monitor.tick"));
        tick.insert(QStringLiteral("identity"), identityName());
        tick.insert(QStringLiteral("time"),
                    QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")));
        return QJsonDocument(tick).toJson(QJsonDocument::Compact);
    }
    virtual void onStarted() {}
    virtual void onStopped() {}

    virtual void onWsTextMessage(const QString& message) {
        if (message == QLatin1String("ping")) {
            for (QWebSocket* client : wsClients_) {
                client->sendTextMessage(QStringLiteral("pong"));
            }
#ifdef SHAREPANEL_GROUPWEB_DROGON
            sc::web::DrogonQtBridge::broadcastText("pong");
#endif
        }
    }

    void broadcastTick() {
        const QByteArray payload = tickMessage();
#ifdef SHAREPANEL_GROUPWEB_DROGON
        sc::web::DrogonQtBridge::broadcastText(
            std::string(payload.constData(), payload.size()));
#endif
        if (wsClients_.isEmpty()) return;
        for (QWebSocket* client : wsClients_) {
            client->sendTextMessage(QString::fromUtf8(payload));
        }
    }

    static QByteArray corsHeaders() {
        return "Access-Control-Allow-Origin: *\r\n"
               "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
               "Access-Control-Allow-Headers: Content-Type, Range\r\n";
    }

    void respond(QTcpSocket* socket, int status, const QByteArray& reason,
                 const QByteArray& contentType, const QByteArray& body,
                 const QByteArray& extraHeaders = QByteArray()) {
        QByteArray head = "HTTP/1.1 " + QByteArray::number(status) + " " +
                          reason + "\r\n";
        head += "Content-Type: " + contentType + "\r\n";
        head += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
        head += extraHeaders;
        head += corsHeaders();
        head += "Cache-Control: no-store\r\n";
        head += "Connection: close\r\n\r\n";
        socket->write(head + body);
        socket->flush();
        socket->disconnectFromHost();
    }

    static QByteArray reasonForStatus(int status) {
        switch (status) {
        case 200: return "OK";
        case 206: return "Partial Content";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 416: return "Range Not Satisfiable";
        default: return "OK";
        }
    }

    void sendResponse(QTcpSocket* socket, const GroupServerHttpResponse& response) {
        respond(socket, response.status,
                response.reason.isEmpty() ? reasonForStatus(response.status)
                                          : response.reason,
                response.contentType, response.body, response.extraHeaders);
    }

private:
    void onNewConnection() {
        while (httpServer_.hasPendingConnections()) {
            QTcpSocket* socket = httpServer_.nextPendingConnection();
            if (!isAllowedManagementPeer(socket->peerAddress())) {
                respond(socket, 403, "Forbidden", "text/plain; charset=utf-8",
                        "private network only");
                socket->disconnectFromHost();
                socket->deleteLater();
                continue;
            }
            buffers_.insert(socket, QByteArray());
            connect(socket, &QTcpSocket::readyRead, this,
                    [this, socket]() { onSocketReadyRead(socket); });
            connect(socket, &QTcpSocket::disconnected, this,
                    [this, socket]() {
                        buffers_.remove(socket);
                        socket->deleteLater();
                    });
        }
    }

    void onSocketReadyRead(QTcpSocket* socket) {
        auto it = buffers_.find(socket);
        if (it == buffers_.end()) return;
        QByteArray& buffer = *it;
        buffer.append(socket->readAll());
        if (buffer.size() > maxRequestBody_ + 8192) {
            respond(socket, 413, "Payload Too Large", "text/plain; charset=utf-8",
                    "request too large");
            buffer.clear();
            socket->disconnectFromHost();
            return;
        }
        const int headerEnd = buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0) return;
        const QList<QByteArray> lines = buffer.left(headerEnd).split('\n');
        if (lines.isEmpty()) {
            respond(socket, 400, "Bad Request", "text/plain; charset=utf-8",
                    "empty request");
            buffer.clear();
            socket->disconnectFromHost();
            return;
        }
        const QList<QByteArray> requestLine = lines.first().trimmed().split(' ');
        if (requestLine.size() < 2) {
            respond(socket, 400, "Bad Request", "text/plain; charset=utf-8",
                    "invalid request line");
            buffer.clear();
            socket->disconnectFromHost();
            return;
        }
        qint64 contentLength = 0;
        QByteArray rangeHeader;
        for (const QByteArray& line : lines) {
            const int colon = line.indexOf(':');
            if (colon <= 0) continue;
            const QByteArray name = line.left(colon).trimmed();
            if (name.compare("Content-Length", Qt::CaseInsensitive) == 0) {
                contentLength = line.mid(colon + 1).trimmed().toLongLong();
            } else if (name.compare("Range", Qt::CaseInsensitive) == 0) {
                rangeHeader = line.mid(colon + 1).trimmed();
            }
        }
        if (contentLength < 0 || contentLength > maxRequestBody_) {
            respond(socket, 413, "Payload Too Large", "text/plain; charset=utf-8",
                    "payload too large");
            buffer.clear();
            socket->disconnectFromHost();
            return;
        }
        const int bodyStart = headerEnd + 4;
        if (buffer.size() < bodyStart + static_cast<int>(contentLength)) return;
        GroupServerHttpRequest request;
        request.method = requestLine.at(0);
        const QUrl url = QUrl::fromEncoded(requestLine.at(1));
        request.path = url.path();
        request.query = QUrlQuery(url);
        request.body = buffer.mid(bodyStart, static_cast<int>(contentLength));
        request.rangeHeader = rangeHeader;
        buffer.clear();
        ++requestCount_;
        if (request.method == "OPTIONS") {
            respond(socket, 204, "No Content", "text/plain; charset=utf-8", "");
            socket->disconnectFromHost();
            return;
        }
        sendResponse(socket, handleRequest(request));
    }

    void onWsNewConnection() {
        while (wsServer_.hasPendingConnections()) {
            QWebSocket* client = wsServer_.nextPendingConnection();
            if (!isAllowedManagementPeer(client->peerAddress())) {
                client->close();
                client->deleteLater();
                continue;
            }
            wsClients_.append(client);
            connect(client, &QWebSocket::textMessageReceived, this,
                    [this](const QString& message) { onWsTextMessage(message); });
            connect(client, &QWebSocket::disconnected, this,
                    [this, client]() {
                        wsClients_.removeAll(client);
                        client->deleteLater();
                    });
        }
    }

#ifdef SHAREPANEL_GROUPWEB_DROGON
    bool startDrogonUpgrade(QString* error) {
        sc::web::DrogonQtBridge::Options options;
        options.host = drogonUpgradeHost_.toStdString();
        options.port = drogonUpgradePort_;
        options.serverName = serverName_.toStdString();
        options.ws.path = "/ws/monitor";
        options.ws.onText = [this](const std::string&, const std::string& text) {
            QMetaObject::invokeMethod(
                this,
                [this, text]() { onWsTextMessage(QString::fromStdString(text)); },
                Qt::QueuedConnection);
        };
        std::string bridgeError;
        if (!sc::web::DrogonQtBridge::start(
                options, this,
                [this](const sc::web::WebRequest& request) {
                    GroupServerHttpRequest legacy;
                    legacy.method = QByteArray::fromStdString(request.method);
                    const QByteArray rawTarget = QByteArray::fromStdString(
                        request.path + request.query);
                    const QUrl url = QUrl::fromEncoded(rawTarget);
                    legacy.path = url.path();
                    legacy.query = QUrlQuery(url);
                    legacy.body = QByteArray::fromStdString(request.body);
                    for (const auto& header : request.headers) {
                        if (header.name == "range") {
                            legacy.rangeHeader =
                                QByteArray::fromStdString(header.value);
                            break;
                        }
                    }
                    const GroupServerHttpResponse response =
                        legacy.method == "OPTIONS"
                            ? GroupServerHttpResponse{}
                            : handleRequest(legacy);
                    sc::web::WebResponse out{
                        legacy.method == "OPTIONS" ? 204 : response.status,
                        response.contentType.toStdString(),
                        std::string(response.body.constData(), response.body.size())};
                    for (const QByteArray& line : response.extraHeaders.split('\n')) {
                        const QByteArray trimmed = line.trimmed();
                        const int colon = trimmed.indexOf(':');
                        if (colon > 0) {
                            out.headers.push_back({
                                trimmed.left(colon).trimmed().toLower().toStdString(),
                                trimmed.mid(colon + 1).trimmed().toStdString()});
                        }
                    }
                    out.headers.push_back({"access-control-allow-origin", "*"});
                    out.headers.push_back({"access-control-allow-methods", "GET, POST, OPTIONS"});
                    out.headers.push_back({"access-control-allow-headers", "Content-Type, Range"});
                    return out;
                },
                &bridgeError)) {
            if (error) *error = QString::fromStdString(bridgeError);
            return false;
        }
        std::cout << "DROGON_WEB_READY displayName="
                  << identityName().toStdString()
                  << " framework=drogon url=http://127.0.0.1:"
                  << drogonUpgradePort_ << "/ legacyPort=" << port_
                  << " wsPath=/ws/monitor" << std::endl;
        return true;
    }
#endif

    GroupServerIdentity identity_;
    QString serverName_;
    QHostAddress host_;
    quint16 port_;
    quint16 wsPort_;
    qint64 maxRequestBody_;
    quint16 drogonUpgradePort_ = 0;
    QString drogonUpgradeHost_ = QStringLiteral("0.0.0.0");
    QTcpServer httpServer_;
    QWebSocketServer wsServer_;
    QTimer* ticker_ = nullptr;
    QHash<QTcpSocket*, QByteArray> buffers_;
    QVector<QWebSocket*> wsClients_;
    int requestCount_ = 0;
};

} // namespace sc::groupserver
