#include "UdpControl.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <QUdpSocket>

namespace syncplayer::fileserver::app {

namespace {

constexpr const char* kMagic = "spfs";
constexpr int kProtocolVersion = 1;
constexpr qint64 kPeerTtlMs = 60000;

QString peerKey(const QHostAddress& address, quint16 port)
{
    return address.toString() + QLatin1Char(':') + QString::number(port);
}

} // namespace

UdpControl::UdpControl(QObject* parent)
    : QObject(parent)
{
}

bool UdpControl::listen(const QString& bindAddress, quint16 port, QString* error)
{
    socket_ = new QUdpSocket(this);
    QHostAddress address = QHostAddress::AnyIPv4;
    if (!bindAddress.isEmpty() && bindAddress != QLatin1String("0.0.0.0")) {
        if (!address.setAddress(bindAddress)) {
            if (error != nullptr) {
                *error = QStringLiteral("无效的 UDP 监听地址：%1").arg(bindAddress);
            }
            delete socket_;
            socket_ = nullptr;
            return false;
        }
    }
    if (!socket_->bind(address, port)) {
        if (error != nullptr) {
            *error = socket_->errorString();
        }
        delete socket_;
        socket_ = nullptr;
        return false;
    }
    localPort_ = socket_->localPort();
    connect(socket_, &QUdpSocket::readyRead, this, &UdpControl::onReadyRead);
    return true;
}

void UdpControl::setStatusProvider(std::function<QJsonObject()> provider)
{
    statusProvider_ = std::move(provider);
}

void UdpControl::setRefreshHandler(std::function<bool(QString*)> handler)
{
    refreshHandler_ = std::move(handler);
}

void UdpControl::setSyncHandler(std::function<void()> handler)
{
    syncHandler_ = std::move(handler);
}

void UdpControl::setServerTarget(const QString& host, quint16 port)
{
    serverHost_ = host;
    serverPort_ = port;
}

void UdpControl::startRegistration(int intervalMs)
{
    if (registerTimer_ == nullptr) {
        registerTimer_ = new QTimer(this);
        connect(registerTimer_, &QTimer::timeout, this, &UdpControl::sendRegister);
    }
    registerTimer_->start(intervalMs > 0 ? intervalMs : 5000);
    sendRegister();
}

bool UdpControl::authorized(const QJsonObject& object) const
{
    if (token_.isEmpty()) {
        return true;
    }
    return object.value(QStringLiteral("token")).toString() == token_;
}

void UdpControl::onReadyRead()
{
    if (socket_ == nullptr) {
        return;
    }
    while (socket_->hasPendingDatagrams()) {
        QByteArray data;
        data.resize(static_cast<int>(socket_->pendingDatagramSize()));
        QHostAddress sender;
        quint16 senderPort = 0;
        const qint64 read = socket_->readDatagram(data.data(), data.size(), &sender, &senderPort);
        if (read <= 0) {
            continue;
        }
        data.resize(static_cast<int>(read));
        handleDatagram(data, sender, senderPort);
    }
}

void UdpControl::handleDatagram(const QByteArray& data, const QHostAddress& sender,
                                quint16 senderPort)
{
    const QJsonObject object = QJsonDocument::fromJson(data).object();
    if (object.value(QStringLiteral("m")).toString() != QLatin1String(kMagic)) {
        return;
    }
    if (!authorized(object)) {
        return;
    }
    const QString cmd = object.value(QStringLiteral("cmd")).toString();
    const QJsonValue id = object.value(QStringLiteral("id"));

    auto reply = [&](QJsonObject result) {
        result.insert(QStringLiteral("m"), QString::fromLatin1(kMagic));
        result.insert(QStringLiteral("v"), kProtocolVersion);
        if (!id.isUndefined()) {
            result.insert(QStringLiteral("id"), id);
        }
        sendJson(result, sender, senderPort);
    };

    if (cmd == QLatin1String("register") && mode_ == Mode::Server) {
        Peer peer;
        peer.address = sender;
        peer.port = static_cast<quint16>(object.value(QStringLiteral("port")).toInt(senderPort));
        peer.lastSeenMs = QDateTime::currentMSecsSinceEpoch();
        peers_.insert(peerKey(sender, peer.port), peer);
        reply(QJsonObject{{QStringLiteral("cmd"), QStringLiteral("registerResult")},
                          {QStringLiteral("ok"), true}});
        return;
    }

    // update / refresh 都表示“源目录有变化，请重扫并通知客户端”；
    // update 是服务端增删素材/灯光文件后的标准指令，refresh 保留兼容。
    if ((cmd == QLatin1String("update") || cmd == QLatin1String("refresh")) &&
        mode_ == Mode::Server) {
        const bool update = cmd == QLatin1String("update");
        QString error;
        const bool ok = refreshHandler_ != nullptr && refreshHandler_(&error);
        QJsonObject result{
            {QStringLiteral("cmd"), update ? QStringLiteral("updateResult")
                                           : QStringLiteral("refreshResult")},
            {QStringLiteral("ok"), ok}};
        if (!ok && !error.isEmpty()) {
            result.insert(QStringLiteral("error"), error);
        }
        if (statusProvider_ != nullptr) {
            const QJsonObject status = statusProvider_();
            for (auto it = status.begin(); it != status.end(); ++it) {
                result.insert(it.key(), it.value());
            }
        }
        reply(result);
        if (ok) {
            notifyClients();
        }
        return;
    }

    if (cmd == QLatin1String("sync") && mode_ == Mode::Client) {
        if (syncHandler_ != nullptr) {
            syncHandler_();
        }
        reply(QJsonObject{{QStringLiteral("cmd"), QStringLiteral("syncResult")},
                          {QStringLiteral("ok"), true}});
        return;
    }

    if (cmd == QLatin1String("status")) {
        QJsonObject status = statusProvider_ != nullptr ? statusProvider_() : QJsonObject{};
        status.insert(QStringLiteral("cmd"), QStringLiteral("status"));
        status.insert(QStringLiteral("ok"), true);
        reply(status);
    }
}

void UdpControl::sendRegister()
{
    if (mode_ != Mode::Client || socket_ == nullptr || serverHost_.isEmpty() ||
        serverPort_ == 0) {
        return;
    }
    QHostAddress address;
    if (!address.setAddress(serverHost_)) {
        return;
    }
    QJsonObject object{{QStringLiteral("m"), QString::fromLatin1(kMagic)},
                       {QStringLiteral("v"), kProtocolVersion},
                       {QStringLiteral("cmd"), QStringLiteral("register")},
                       {QStringLiteral("port"), static_cast<int>(localPort_)},
                       {QStringLiteral("version"), kProtocolVersion}};
    if (!token_.isEmpty()) {
        object.insert(QStringLiteral("token"), token_);
    }
    sendJson(object, address, serverPort_);
}

void UdpControl::notifyClients()
{
    if (socket_ == nullptr) {
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QJsonObject status = statusProvider_ != nullptr ? statusProvider_() : QJsonObject{};
    QJsonObject message{{QStringLiteral("m"), QString::fromLatin1(kMagic)},
                        {QStringLiteral("v"), kProtocolVersion},
                        {QStringLiteral("cmd"), QStringLiteral("sync")},
                        {QStringLiteral("revision"),
                         status.value(QStringLiteral("revision")).toInt()}};
    if (!token_.isEmpty()) {
        message.insert(QStringLiteral("token"), token_);
    }
    for (auto it = peers_.begin(); it != peers_.end();) {
        if (now - it->lastSeenMs > kPeerTtlMs) {
            it = peers_.erase(it);
            continue;
        }
        sendJson(message, it->address, it->port);
        ++it;
    }
}

void UdpControl::sendJson(const QJsonObject& object, const QHostAddress& address, quint16 port)
{
    if (socket_ == nullptr || port == 0) {
        return;
    }
    const QByteArray data = QJsonDocument(object).toJson(QJsonDocument::Compact);
    socket_->writeDatagram(data, address, port);
}

} // namespace syncplayer::fileserver::app
