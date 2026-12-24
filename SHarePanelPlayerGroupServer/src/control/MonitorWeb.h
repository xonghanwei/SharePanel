#pragma once

#include <QByteArray>
#include <QHash>
#include <QHostAddress>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrlQuery>

#include <cstdint>

#include "SharePanel/GroupServerBase/GroupServerWebBase.h"

class QTcpServer;
class QTcpSocket;
class QWebSocket;
class QWebSocketServer;

namespace spgs::control {

class RoomManagerRegistry;

// Returns true for loopback and RFC1918 private peers, including IPv4-mapped
// IPv6 addresses produced by dual-stack listeners on Linux.
inline bool isAllowedMonitorPeer(const QHostAddress& address)
{
    return sc::groupserver::GroupServerWebBase::isAllowedManagementPeer(address);
}

// Monitoring TV wall HTTP + WebSocket console for all rooms managed by this
// player group server. Transport/allowlist/tick are inherited from the common
// group server Web base; identity-specific APIs and page are implemented here.
class MonitorWeb final : public sc::groupserver::GroupServerWebBase {
public:
    static constexpr sc::groupserver::GroupServerIdentity kIdentity =
        sc::groupserver::GroupServerIdentity::AvManagement;

    explicit MonitorWeb(const RoomManagerRegistry& registry,
                        quint16 port = 19610,
                        quint16 wsPort = 0,
                        QObject* parent = nullptr);
    ~MonitorWeb() override;

    bool start(QString* error = nullptr)
    {
        return sc::groupserver::GroupServerWebBase::start(error);
    }

private:
    sc::groupserver::GroupServerHttpResponse handleRequest(
        const sc::groupserver::GroupServerHttpRequest& request) override;
    QByteArray tickMessage() override;
    void onStarted() override;
    void onStopped() override;

    QByteArray handleGet(const QString& path, const QUrlQuery& query,
                         QByteArray* contentType);
    QByteArray handleStream(const QUrlQuery& query,
                            const QByteArray& rangeHeader,
                            int* status,
                            QByteArray* contentType,
                            QByteArray* extraHeaders);
    QByteArray playbackStateJson(const QUrlQuery& query);
    QByteArray handlePost(const QString& path, const QByteArray& body,
                          const QUrlQuery& query);
    QByteArray handleUpload(const QByteArray& body, const QUrlQuery& query);
    QByteArray handleCommand(const QByteArray& body);
    QByteArray renderWall();
    QByteArray roomsJson();
    QByteArray playersJson();
    QByteArray filesJson(const QUrlQuery& query);
    QByteArray logsJson(const QUrlQuery& query);
    QByteArray dispatchProgressJson(const QString& batchId = QString());

    const RoomManagerRegistry& registry_;
};

} // namespace spgs::control
