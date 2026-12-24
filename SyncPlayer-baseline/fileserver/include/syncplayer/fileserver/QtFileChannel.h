#pragma once

#include <QObject>
#include <QString>
#include <QThread>

#include <atomic>
#include <functional>

#include "syncplayer/fileserver/IFileChannel.h"
#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/protocol/WireTypes.h"

class QTcpSocket;
class QTimer;

Q_DECLARE_METATYPE(syncplayer::protocol::Message)

namespace syncplayer::fileserver {

// 文件线程中的 socket 工作对象：只做连接、拆帧、编解码。
class QtFileChannelWorker final : public QObject {
    Q_OBJECT

public:
    QtFileChannelWorker(QString host, quint16 port);
    ~QtFileChannelWorker() override;

    void start();
    void stop();
    void write(const protocol::Message& message);

signals:
    void readyChanged(bool ready);
    void messageReceived(syncplayer::protocol::Message message);
    void failed(QString text);

private:
    void onConnected();
    void onReadyRead();
    void onDisconnected();

    QString host_;
    quint16 port_ = 0;
    QTcpSocket* socket_ = nullptr;
    protocol::FrameDecoder decoder_{protocol::kMaxPayloadBytes};
};

// 素材文件通道门面：运行在主线程，socket 固定在独立线程。
class QtFileChannel final : public QObject, public IFileChannel {
    Q_OBJECT

public:
    QtFileChannel(QString host, quint16 port, QObject* parent = nullptr);
    ~QtFileChannel() override;

    QtFileChannel(const QtFileChannel&) = delete;
    QtFileChannel& operator=(const QtFileChannel&) = delete;

    void setSink(IFileChannelSink* sink) override;
    void setSession(const protocol::AuthBlock& auth) override;
    bool open() override;
    void close() override;
    bool isReady() const override;
    bool send(const protocol::Message& message) override;
    protocol::Role role() const override;

private:
    void notifyState(bool ready);
    void scheduleReconnect();
    void restartWorker();

    QString host_;
    quint16 port_ = 0;
    QThread thread_;
    QtFileChannelWorker* worker_ = nullptr;
    QTimer* reconnectTimer_ = nullptr;
    IFileChannelSink* sink_ = nullptr;
    protocol::AuthBlock auth_;
    bool hasSession_ = false;
    bool wanted_ = false;
    bool opening_ = false;
    std::atomic<bool> ready_{false};
};

} // namespace syncplayer::fileserver
