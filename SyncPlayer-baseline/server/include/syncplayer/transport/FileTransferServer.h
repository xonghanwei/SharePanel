#pragma once

#include <QObject>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>

#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/protocol/WireTypes.h"

class QHostAddress;
class QTcpServer;
class QTcpSocket;

namespace syncplayer::transport {

// 素材/灯光文件通道服务端：监听独立端口，accept/读写/编解码全部在专用线程执行。
// 不做连接级鉴权：每条 TCP 连接以 connectionId 作为身份，握手完成即可收发。
class FileTransferServer final : public QObject {
    Q_OBJECT

public:
    using MessageFn = std::function<void(quint64 connectionId,
                                         protocol::RoomId roomId,
                                         protocol::Role role,
                                         protocol::Guid sessionId,
                                         protocol::Message message)>;
    // 断开时带上该文件连接最近一次上报的会话身份，供会话层按房间/角色/会话收尾。
    using ClosedFn = std::function<void(quint64 connectionId,
                                        protocol::RoomId roomId,
                                        protocol::Role role,
                                        protocol::Guid sessionId)>;

    explicit FileTransferServer(QObject* parent = nullptr);
    ~FileTransferServer() override;

    FileTransferServer(const FileTransferServer&) = delete;
    FileTransferServer& operator=(const FileTransferServer&) = delete;

    void setMessageHandler(MessageFn fn);
    void setClosedHandler(ClosedFn fn);

    // 必须在对象所属文件线程调用。
    bool listen(const QHostAddress& address, quint16 port, std::string& error);
    void close();

    // 线程安全：可从控制线程调用，内部投递到文件线程。
    bool sendToConnection(quint64 connectionId, const protocol::Message& message);
    void broadcast(const protocol::Message& message);

    bool isListening() const noexcept { return listening_.load(); }
    quint16 port() const noexcept { return port_.load(); }

private:
    struct ConnectionState {
        QTcpSocket* socket = nullptr;
        protocol::FrameDecoder decoder{protocol::kMaxPayloadBytes};
        // 仅作展示/日志用途，不参与路由；身份始终是 connectionId。
        protocol::RoomId roomId = 0;
        protocol::Role role = protocol::Role::Replica;
        protocol::Guid sessionId{};
    };

    void post(std::function<void()> task);
    void handleNewConnections();
    void handleReadyRead(quint64 connectionId);
    void handleDisconnected(quint64 connectionId);
    bool processMessage(quint64 connectionId, protocol::Message message);
    void dispatchSend(quint64 connectionId, const protocol::Message& message);
    void dispatchBroadcast(const protocol::Message& message);
    void writeMessage(quint64 connectionId, const protocol::Message& message);
    void sendErrorAndClose(quint64 connectionId,
                           protocol::ErrorCode code,
                           const std::string& detail);
    void removeConnection(quint64 connectionId, bool notifyClosed = true);

    QTcpServer* server_ = nullptr;
    std::map<quint64, ConnectionState> connections_;
    quint64 nextConnectionId_ = 1;
    std::atomic<bool> listening_{false};
    std::atomic<quint16> port_{0};
    MessageFn message_;
    ClosedFn closed_;
};

} // namespace syncplayer::transport
