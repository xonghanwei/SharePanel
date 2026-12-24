#pragma once

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>

#include <cstdint>

class QTcpServer;
class QTcpSocket;
class QNetworkAccessManager;
class QNetworkReply;
class QTimer;
class QWebSocket;
class QWebSocketServer;

namespace spgs::ui {

// Embedded Web console for player-management-ui. Serves the exact same HTML
// page as the upstream room server and proxies /api/* to it, so the desktop
// UI and a browser opened on the local Web port always share one view.
class ManagementWebProxy final : public QObject {
public:
    explicit ManagementWebProxy(const QString& upstreamHost,
                                quint16 upstreamPort,
                                quint16 httpPort = 19710,
                                quint16 wsPort = 0,
                                QObject* parent = nullptr);
    ~ManagementWebProxy() override;

    bool start(QString* error = nullptr);
    void stop();

    quint16 port() const noexcept { return port_; }
    quint16 wsPort() const noexcept { return wsPort_; }
    int requestCount() const noexcept { return requestCount_; }

private:
    void onNewConnection();
    void onReadyRead(QTcpSocket* socket);
    void handleRequest(QTcpSocket* socket, const QByteArray& raw);
    void respond(QTcpSocket* socket, const QByteArray& status,
                 const QByteArray& contentType, const QByteArray& body);
    void forward(QTcpSocket* socket, const QString& method,
                 const QString& target, const QByteArray& body,
                 const QByteArray& contentType, bool rootHtml);
    void onUpstreamFinished(QNetworkReply* reply);
    void onWsNewConnection();
    void broadcastTick();

    QString upstreamHost_;
    quint16 upstreamPort_ = 19610;
    quint16 port_ = 19710;
    quint16 wsPort_ = 0;
    QTcpServer* httpServer_ = nullptr;
    QWebSocketServer* wsServer_ = nullptr;
    QNetworkAccessManager* net_ = nullptr;
    QTimer* tick_ = nullptr;
    QList<QWebSocket*> wsClients_;
    QHash<QTcpSocket*, QByteArray> buffers_;
    QHash<QNetworkReply*, QTcpSocket*> pending_;
    int requestCount_ = 0;
};

} // namespace spgs::ui
