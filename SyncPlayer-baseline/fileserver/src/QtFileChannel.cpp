#include "syncplayer/fileserver/QtFileChannel.h"

#include <QMetaObject>
#include <QTimer>
#include <QTcpSocket>

#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace syncplayer::fileserver {
namespace {

template <typename T, typename = void>
struct HasAuth : std::false_type {
};

template <typename T>
struct HasAuth<T, std::void_t<decltype(std::declval<T>().auth)>> : std::true_type {
};

void injectAuth(protocol::Message& message, const protocol::AuthBlock& auth)
{
    std::visit(
        [&auth](auto& value) {
            using Value = std::decay_t<decltype(value)>;
            if constexpr (HasAuth<Value>::value) {
                value.auth = auth;
            }
        },
        message);
}

} // namespace

QtFileChannelWorker::QtFileChannelWorker(QString host, quint16 port)
    : host_(std::move(host))
    , port_(port)
{
}

QtFileChannelWorker::~QtFileChannelWorker()
{
    if (socket_ != nullptr) {
        socket_->disconnect(this);
        socket_->abort();
        socket_->deleteLater();
        socket_ = nullptr;
    }
}

void QtFileChannelWorker::start()
{
    if (socket_ == nullptr) {
        socket_ = new QTcpSocket(this);
        connect(socket_, &QTcpSocket::connected, this, [this] { onConnected(); });
        connect(socket_, &QTcpSocket::readyRead, this, [this] { onReadyRead(); });
        connect(socket_, &QTcpSocket::disconnected, this, [this] { onDisconnected(); });
        connect(socket_, &QTcpSocket::errorOccurred, this,
                [this](QAbstractSocket::SocketError) {
                    emit failed(socket_ != nullptr ? socket_->errorString() : QString());
                    // 连接失败（如服务端尚未监听）不会触发 disconnected，必须主动上报
                    // “未就绪”，否则外层不会排重连，文件通道会永久停在半开状态。
                    emit readyChanged(false);
                });
    }
    if (socket_->state() != QAbstractSocket::UnconnectedState) {
        socket_->abort();
    }
    decoder_.reset();
    socket_->connectToHost(host_, port_);
}

void QtFileChannelWorker::stop()
{
    if (socket_ != nullptr) {
        socket_->abort();
    }
}

void QtFileChannelWorker::write(const protocol::Message& message)
{
    if (socket_ == nullptr || socket_->state() != QAbstractSocket::ConnectedState) {
        return;
    }
    std::vector<std::uint8_t> frame;
    const protocol::WireStatus status = protocol::encodeMessage(message, frame);
    if (!status.ok()) {
        emit failed(QString::fromStdString(status.detail));
        return;
    }
    socket_->write(reinterpret_cast<const char*>(frame.data()),
                   static_cast<qint64>(frame.size()));
    socket_->flush();
}

void QtFileChannelWorker::onConnected()
{
    emit readyChanged(true);
}

void QtFileChannelWorker::onReadyRead()
{
    if (socket_ == nullptr) {
        return;
    }
    const QByteArray bytes = socket_->readAll();
    decoder_.append(reinterpret_cast<const std::uint8_t*>(bytes.constData()),
                    static_cast<std::size_t>(bytes.size()));
    for (;;) {
        const protocol::FrameDecodeResult frame = decoder_.nextFrame();
        if (frame.status.needMoreData()) {
            return;
        }
        if (!frame.status.ok()) {
            emit failed(QString::fromStdString(frame.status.detail));
            socket_->abort();
            return;
        }
        protocol::MessageDecodeResult decoded = protocol::decodeFramePayload(
            frame.frame.header, protocol::ByteView(frame.frame.payload));
        if (!decoded.status.ok() || !decoded.message.has_value()) {
            emit failed(QString::fromStdString(decoded.status.detail));
            socket_->abort();
            return;
        }
        emit messageReceived(std::move(*decoded.message));
    }
}

void QtFileChannelWorker::onDisconnected()
{
    decoder_.reset();
    emit readyChanged(false);
}

QtFileChannel::QtFileChannel(QString host, quint16 port, QObject* parent)
    : QObject(parent)
    , host_(std::move(host))
    , port_(port)
{
    qRegisterMetaType<protocol::Message>("syncplayer::protocol::Message");

    worker_ = new QtFileChannelWorker(host_, port_);
    worker_->moveToThread(&thread_);
    connect(&thread_, &QThread::finished, worker_, &QObject::deleteLater);
    connect(worker_, &QtFileChannelWorker::readyChanged, this,
            [this](bool ready) {
                opening_ = false;
                if (ready) {
                    if (reconnectTimer_ != nullptr) {
                        reconnectTimer_->stop();
                    }
                    notifyState(true);
                } else {
                    notifyState(false);
                    if (wanted_) {
                        scheduleReconnect();
                    }
                }
            });
    connect(worker_, &QtFileChannelWorker::messageReceived, this,
            [this](const protocol::Message& message) {
                if (sink_ != nullptr) {
                    sink_->onFileChannelMessage(message);
                }
            });
    connect(worker_, &QtFileChannelWorker::failed, this, [this](const QString& text) {
        if (sink_ != nullptr) {
            sink_->onFileChannelError(text.toStdString());
        }
    });

    reconnectTimer_ = new QTimer(this);
    reconnectTimer_->setSingleShot(true);
    reconnectTimer_->setInterval(2000);
    connect(reconnectTimer_, &QTimer::timeout, this, [this] {
        if (wanted_) {
            restartWorker();
        }
    });

    thread_.start();
}

QtFileChannel::~QtFileChannel()
{
    close();
    sink_ = nullptr;
    thread_.quit();
    thread_.wait();
}

void QtFileChannel::setSink(IFileChannelSink* sink)
{
    sink_ = sink;
}

void QtFileChannel::setSession(const protocol::AuthBlock& auth)
{
    // 仅更新会话身份（供点选等房间动作使用），不因换会话重连文件通道。
    // 但有两种情况必须在会话就绪时补动作：
    // 1) 控制通道断开时 close() 已把通道停掉（wanted_=false 之外 ready_ 也为 false），
    //    会话恢复后要重新打开，否则素材库永远不会再同步（列表为空）。
    // 2) 文件通道先于会话建好，此前发出的列表请求带的是空身份会被服务端拒绝，
    //    这里重新通知一次就绪，让上层用有效身份重发列表请求。
    auth_ = auth;
    hasSession_ = true;
    if (!wanted_) {
        // 控制通道断开时 close() 已停掉文件通道；会话恢复必须重新打开。
        // 之前这里直接 return，导致主播先在服务端未起时启动、控制通道重连成功后
        // 文件通道永远不再打开（素材库/灯光库列表一直为空，且没有任何日志）。
        open();
        return;
    }
    if (!ready_.load() && !opening_) {
        open();
        return;
    }
    if (ready_.load() && sink_ != nullptr) {
        // ready_ 未变化，notifyState() 不会触发回调，这里直接通知“可用”。
        sink_->onFileChannelState(true);
    }
}

bool QtFileChannel::open()
{
    if (wanted_ && (ready_.load() || opening_)) {
        return true;
    }
    wanted_ = true;
    opening_ = true;
    if (reconnectTimer_ != nullptr) {
        reconnectTimer_->stop();
    }
    restartWorker();
    return true;
}

void QtFileChannel::close()
{
    wanted_ = false;
    opening_ = false;
    // 会话身份随控制通道失效：重连后必须等新的 setSession() 才能发带鉴权的请求，
    // 否则会拿旧 token 请求清单被服务端拒绝。
    hasSession_ = false;
    if (reconnectTimer_ != nullptr) {
        reconnectTimer_->stop();
    }
    if (worker_ != nullptr) {
        QMetaObject::invokeMethod(worker_, [worker = worker_] { worker->stop(); },
                                  Qt::QueuedConnection);
    }
    notifyState(false);
}

bool QtFileChannel::isReady() const
{
    return ready_.load();
}

bool QtFileChannel::send(const protocol::Message& message)
{
    // 没有会话身份时消息里的 AuthBlock 全为 0，服务端会按协议错误直接断开连接，
    // 因此这里先拦住，等 setSession() 后重新通知就绪再发。
    if (!ready_.load() || worker_ == nullptr || !hasSession_) {
        return false;
    }
    protocol::Message copy = message;
    injectAuth(copy, auth_);
    QMetaObject::invokeMethod(
        worker_,
        [worker = worker_, copy = std::move(copy)] { worker->write(copy); },
        Qt::QueuedConnection);
    return true;
}

protocol::Role QtFileChannel::role() const
{
    return auth_.role;
}

void QtFileChannel::notifyState(bool ready)
{
    const bool wasReady = ready_.exchange(ready);
    if (wasReady != ready && sink_ != nullptr) {
        sink_->onFileChannelState(ready);
    }
}

void QtFileChannel::scheduleReconnect()
{
    if (reconnectTimer_ != nullptr && !reconnectTimer_->isActive()) {
        reconnectTimer_->start();
    }
}

void QtFileChannel::restartWorker()
{
    if (worker_ == nullptr) {
        return;
    }
    opening_ = true;
    QMetaObject::invokeMethod(worker_, [worker = worker_] { worker->start(); },
                              Qt::QueuedConnection);
}

} // namespace syncplayer::fileserver
