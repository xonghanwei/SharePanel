#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>

#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <string>

#include "syncplayer/fileserver/ControlCodec.h"
#include "syncplayer/fileserver/FileServer.h"
#include "syncplayer/transport/FileTransferServer.h"

class QLocalServer;
class QLocalSocket;

namespace syncplayer::fileserver::app {

// 独立 fileserver 的控制面：服务端通过命名管道下发文件通道消息、
// 素材库操作，并把 FileServer 需要发给会话的消息回传服务端。
class ControlServer final : public QObject {
    Q_OBJECT

public:
    ControlServer(fileserver::FileServer& files,
                  transport::FileTransferServer& transfer,
                  QObject* parent = nullptr);

    bool listen(const QString& pipeName, QString* error);
    void setFilePort(quint16 port);

    // FileServer 回调实现。
    bool sendMessage(protocol::RoomId roomId, protocol::Role role,
                     protocol::Guid sessionId, const protocol::Message& message);
    void broadcastMessage(const protocol::Message& message);
    bool canRefresh(std::string& reason);
    void post(std::function<void()> task);

    // FileTransferServer 回调实现。
    void onFileMessage(quint64 connectionId, protocol::RoomId roomId,
                       protocol::Role role, protocol::Guid sessionId,
                       protocol::Message message);
    void onFileClosed(quint64 connectionId, protocol::RoomId roomId,
                      protocol::Role role, protocol::Guid sessionId);

private:
    void onNewConnection();
    void onReadyRead();
    void onSocketDisconnected();
    void handleObject(const QJsonObject& object);
    void handleRequest(const QJsonObject& object);
    void sendFrame(const QJsonObject& object);
    QJsonObject snapshot() const;

    fileserver::FileServer& files_;
    transport::FileTransferServer& transfer_;
    QLocalServer* server_ = nullptr;
    QLocalSocket* socket_ = nullptr;
    control::StreamReader reader_;
    quint16 filePort_ = 0;
    std::map<std::string, quint64> sessionConnections_;
    quint64 nextRequestId_ = 1;

    // canRefresh 同步等待：FileServer 在其事件线程调用，等待服务端回执。
    bool refreshWaiting_ = false;
    bool refreshAllowed_ = false;
    std::string refreshReason_;
    quint64 refreshRequestId_ = 0;
    void* refreshLoop_ = nullptr;
};

} // namespace syncplayer::fileserver::app
