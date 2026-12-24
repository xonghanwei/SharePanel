#include "syncplayer/sdk/QtTcpClientTransport.h"

#include <QByteArray>
#include <QTimer>

#include <algorithm>
#include <utility>

namespace syncplayer::sdk {

QtTcpClientTransport::QtTcpClientTransport(QString host, quint16 port, QObject* parent)
    : QObject(parent)
    , host_(std::move(host))
    , port_(port)
    , ports_{port}
{
    connectTimer_ = new QTimer(this);
    connectTimer_->setSingleShot(true);
    connect(connectTimer_, &QTimer::timeout,
            this, &QtTcpClientTransport::handleConnectTimeout);
    connect(&socket_, &QTcpSocket::connected, this, &QtTcpClientTransport::handleConnected);
    connect(&socket_, &QTcpSocket::readyRead, this, &QtTcpClientTransport::handleReadyRead);
    connect(&socket_, &QTcpSocket::disconnected, this,
            &QtTcpClientTransport::handleDisconnected);
    connect(&socket_, &QTcpSocket::errorOccurred, this,
            &QtTcpClientTransport::handleError);
}

QtTcpClientTransport::~QtTcpClientTransport() = default;

void QtTcpClientTransport::setBackupPort(quint16 port)
{
    if (port == 0) {
        return;
    }
    if (std::find(ports_.begin(), ports_.end(), port) == ports_.end()) {
        ports_.push_back(port);
    }
}

quint16 QtTcpClientTransport::activePort() const
{
    return ports_.empty() ? port_ : ports_[portIndex_ % ports_.size()];
}

void QtTcpClientTransport::setSink(IClientTransportSink* sink)
{
    sink_ = sink;
}

bool QtTcpClientTransport::open()
{
    if (socket_.state() != QAbstractSocket::UnconnectedState) {
        return true;
    }
    closedNotified_ = false;
    // 一次 open 内把所有候选端口各试一次；主端口堵塞时自动切到备用端口。
    attemptsLeft_ = ports_.size();
    connectToCurrentPort();
    return true;
}

void QtTcpClientTransport::connectToCurrentPort()
{
    connecting_ = true;
    switchingPort_ = true;
    socket_.abort();
    switchingPort_ = false;
    socket_.connectToHost(host_, activePort());
    connectTimer_->start(1500);
}

void QtTcpClientTransport::tryNextPort()
{
    if (attemptsLeft_ > 1) {
        --attemptsLeft_;
        portIndex_ = (portIndex_ + 1) % ports_.size();
        connectToCurrentPort();
        return;
    }
    attemptsLeft_ = 0;
    connecting_ = false;
    notifyClosed(true);
}

void QtTcpClientTransport::send(protocol::ByteView data)
{
    if (socket_.state() != QAbstractSocket::ConnectedState) {
        return;
    }
    socket_.write(reinterpret_cast<const char*>(data.data),
                  static_cast<qint64>(data.size));
    socket_.flush();
}

void QtTcpClientTransport::close()
{
    if (socket_.state() == QAbstractSocket::UnconnectedState) {
        notifyClosed(false);
        return;
    }
    socket_.disconnectFromHost();
}

void QtTcpClientTransport::abort()
{
    socket_.abort();
    notifyClosed(false);
}

bool QtTcpClientTransport::isOpen() const
{
    return socket_.state() == QAbstractSocket::ConnectedState;
}

void QtTcpClientTransport::handleConnected()
{
    connecting_ = false;
    if (connectTimer_ != nullptr) {
        connectTimer_->stop();
    }
    closedNotified_ = false;
    if (sink_ != nullptr) {
        sink_->onTransportConnected();
    }
}

void QtTcpClientTransport::handleReadyRead()
{
    const QByteArray data = socket_.readAll();
    if (sink_ != nullptr && !data.isEmpty()) {
        sink_->onTransportBytes(protocol::ByteView(
            reinterpret_cast<const std::uint8_t*>(data.constData()),
            static_cast<std::size_t>(data.size())));
    }
}

void QtTcpClientTransport::handleDisconnected()
{
    if (switchingPort_ || connecting_) {
        return;
    }
    notifyClosed(true);
    // 下次重连优先尝试另一个控制端口。
    if (ports_.size() > 1) {
        portIndex_ = (portIndex_ + 1) % ports_.size();
    }
}

void QtTcpClientTransport::handleError(QAbstractSocket::SocketError error)
{
    (void)error;
    if (switchingPort_) {
        return;
    }
    if (connecting_) {
        // 当前端口连不上：立刻切换备用端口，不等超时。
        if (connectTimer_ != nullptr) {
            connectTimer_->stop();
        }
        connecting_ = false;
        tryNextPort();
        return;
    }
    if (socket_.state() == QAbstractSocket::UnconnectedState) {
        notifyClosed(true);
    }
}

void QtTcpClientTransport::handleConnectTimeout()
{
    if (!connecting_) {
        return;
    }
    connecting_ = false;
    switchingPort_ = true;
    socket_.abort();
    switchingPort_ = false;
    tryNextPort();
}

void QtTcpClientTransport::notifyClosed(bool peerClosed)
{
    if (closedNotified_) {
        return;
    }
    closedNotified_ = true;
    if (sink_ != nullptr) {
        sink_->onTransportClosed(peerClosed);
    }
}

} // namespace syncplayer::sdk
