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

using TcpDataHandler =
    std::function<void(quint64 clientId, const QByteArray& payload)>;
using TcpErrorHandler = std::function<void(const std::string& message)>;
using TcpRejectHandler = std::function<void(const std::string& reason)>;

class ITcpControlChannel {
public:
    virtual ~ITcpControlChannel() = default;

    virtual bool start(quint16 port) = 0;
    virtual bool connectTo(const std::string& host, quint16 port) = 0;
    virtual bool send(const QByteArray& bytes) = 0;
    virtual bool broadcast(const QByteArray& bytes) = 0;
    virtual void close() = 0;

    virtual void setDataHandler(TcpDataHandler handler) = 0;
    virtual void setErrorHandler(TcpErrorHandler handler) = 0;

    bool send(const Bytes& bytes) { return send(bytesToQByteArray(bytes)); }
    bool broadcast(const Bytes& bytes) { return broadcast(bytesToQByteArray(bytes)); }
};

class TcpServerChannelPrivate;

class TcpServerChannel final : public QObject, public ITcpControlChannel {
public:
    explicit TcpServerChannel(QObject* parent = nullptr);
    ~TcpServerChannel() override;

    bool start(quint16 port) override;
    bool connectTo(const std::string&, quint16) override { return false; }
    bool send(const QByteArray& bytes) override;
    bool broadcast(const QByteArray& bytes) override;
    void close() override;

    void setDataHandler(TcpDataHandler handler) override;
    void setErrorHandler(TcpErrorHandler handler) override;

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

    bool start(quint16) override { return false; }
    bool connectTo(const std::string& host, quint16 port) override;
    bool send(const QByteArray& bytes) override;
    bool broadcast(const QByteArray& bytes) override;
    void close() override;

    void setDataHandler(TcpDataHandler handler) override;
    void setErrorHandler(TcpErrorHandler handler) override;
    void setRejectHandler(TcpRejectHandler handler);

    void setMaxFrameBytes(quint32 maxBytes);
    bool isConnected() const;
    bool connectionRejected() const;
    std::string rejectionReason() const;

private:
    std::unique_ptr<TcpClientChannelPrivate> d_;
};

} // namespace sc
