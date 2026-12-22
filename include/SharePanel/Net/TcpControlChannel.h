#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtGlobal>

#include "SharePanel/Core/MessageHeader.h"
#include "SharePanel/Core/Types.h"

namespace sc {

struct TcpFrame {
    quint32 length = 0;
    QByteArray payload;

    static QByteArray encode(const QByteArray& payload);
};

QByteArray bytesToQByteArray(const Bytes& bytes);
Bytes qByteArrayToBytes(const QByteArray& bytes);

QByteArray encodeTcpRejectPayload(const std::string& reason);
bool decodeTcpRejectPayload(const QByteArray& payload, std::string& reason);

QByteArray encodeTcpHeartbeatPayload(const QByteArray& body);
bool decodeTcpHeartbeatPayload(const QByteArray& payload, QByteArray& body);
QByteArray encodeTcpHeartbeatReplyPayload(const QByteArray& body,
                                          const QByteArray& suffix);
bool decodeTcpHeartbeatReplyPayload(const QByteArray& payload,
                                    const QByteArray& suffix,
                                    QByteArray& body);

using TcpDataHandler =
    std::function<void(quint64 clientId, const QByteArray& payload)>;
using TcpErrorHandler = std::function<void(const std::string& message)>;
using TcpRejectHandler = std::function<void(const std::string& reason)>;
// Reports a client that left the server so the group runtime can drop the
// corresponding session.
using TcpDisconnectHandler = std::function<void(quint64 clientId)>;

inline constexpr const char* kTcpHeartbeatRequestMagic = "SHBQ";
inline constexpr const char* kTcpHeartbeatReplyMagic = "SHBP";

struct TcpHeartbeatOptions {
    bool enabled = false;
    std::uint32_t intervalMs = kDefaultHeartbeatIntervalMs;
    std::uint32_t timeoutMultiplier = 3;
    Bytes payload;
    Bytes replySuffix = Bytes{'!', '!'};
};

enum class TcpHeartbeatStatus : std::uint8_t {
    Reply = 0,
    Timeout = 1
};

using TcpHeartbeatHandler =
    std::function<void(TcpHeartbeatStatus status,
                       const Bytes& payload,
                       std::uint64_t rttUs,
                       std::uint32_t missed)>;

struct TcpHeartbeatState {
    bool enabled = false;
    bool alive = false;
    std::uint64_t lastSentUs = 0;
    std::uint64_t lastReplyUs = 0;
    std::uint64_t lastRttUs = 0;
    std::uint32_t missed = 0;
};

class ITcpControlChannel {
public:
    virtual ~ITcpControlChannel() = default;

    virtual bool start(quint16 port) = 0;
    virtual bool connectTo(const std::string& host, quint16 port) = 0;
    virtual bool send(const QByteArray& bytes) = 0;
    virtual bool broadcast(const QByteArray& bytes) = 0;
    virtual bool sendToClient(quint64 clientId, const QByteArray& bytes) {
        Q_UNUSED(clientId);
        Q_UNUSED(bytes);
        return false;
    }
    virtual void close() = 0;

    virtual void setDataHandler(TcpDataHandler handler) = 0;
    virtual void setErrorHandler(TcpErrorHandler handler) = 0;

    bool send(const Bytes& bytes) { return send(bytesToQByteArray(bytes)); }
    bool broadcast(const Bytes& bytes) { return broadcast(bytesToQByteArray(bytes)); }
    bool sendToClient(quint64 clientId, const Bytes& bytes) {
        return sendToClient(clientId, bytesToQByteArray(bytes));
    }
};

class TcpServerChannelPrivate;

class TcpServerChannel final : public QObject, public ITcpControlChannel {
public:
    explicit TcpServerChannel(QObject* parent = nullptr);
    ~TcpServerChannel() override;

    using ITcpControlChannel::sendToClient;

    bool start(quint16 port) override;
    bool connectTo(const std::string&, quint16) override { return false; }
    bool send(const QByteArray& bytes) override;
    bool broadcast(const QByteArray& bytes) override;
    bool sendToClient(quint64 clientId, const QByteArray& bytes) override;
    void close() override;

    void setDataHandler(TcpDataHandler handler) override;
    // Non-overriding tap: observes every inbound payload in addition to the
    // installed dataHandler (used to keep protocol handling intact).
    void setDataObserver(TcpDataHandler handler);
    void setErrorHandler(TcpErrorHandler handler) override;

    // Invoked on the server thread when a client connection is closed. The
    // handler runs before the socket is released.
    void setDisconnectHandler(TcpDisconnectHandler handler);

    void setHeartbeatReplyEnabled(bool enabled);
    bool heartbeatReplyEnabled() const;
    void setHeartbeatReplySuffix(const Bytes& suffix);
    Bytes heartbeatReplySuffix() const;

    void setMaxFrameBytes(quint32 maxBytes);
    void setMaxClientCount(std::size_t count);
    void setMaxPendingFramesPerClient(std::size_t frames);
    void setMaxPendingBytesPerClient(std::size_t bytes);
    quint16 serverPort() const;
    int clientCount() const;
    std::size_t maxClientCount() const;
    std::size_t rejectedConnectionCount() const;
    std::size_t slowClientDisconnectCount() const;
    std::size_t pendingWriteBytes() const;

private:
    std::unique_ptr<TcpServerChannelPrivate> d_;
};

class TcpClientChannelPrivate;

class TcpClientChannel final : public QObject, public ITcpControlChannel {
public:
    explicit TcpClientChannel(QObject* parent = nullptr);
    ~TcpClientChannel() override;

    using ITcpControlChannel::sendToClient;

    bool start(quint16) override { return false; }
    bool connectTo(const std::string& host, quint16 port) override;
    bool send(const QByteArray& bytes) override;
    bool broadcast(const QByteArray& bytes) override;
    void close() override;

    void setDataHandler(TcpDataHandler handler) override;
    void setErrorHandler(TcpErrorHandler handler) override;
    void setRejectHandler(TcpRejectHandler handler);

    void setHeartbeatOptions(const TcpHeartbeatOptions& options);
    TcpHeartbeatOptions heartbeatOptions() const;
    void setHeartbeatHandler(TcpHeartbeatHandler handler);
    bool sendHeartbeatNow();
    TcpHeartbeatState heartbeatState() const;

    void setMaxFrameBytes(quint32 maxBytes);
    bool isConnected() const;
    bool connectionRejected() const;
    std::string rejectionReason() const;

private:
    std::unique_ptr<TcpClientChannelPrivate> d_;
};

} // namespace sc
