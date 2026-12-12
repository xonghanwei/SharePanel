#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <QByteArray>
#include <QNetworkAccessManager>
#include <QObject>
#include <QTcpSocket>
#include <QTimer>

#include "SharePanel/Core/Types.h"

namespace sc {

enum class CloudTransportType : std::uint8_t {
    Mqtt = 0,
    WebSocket = 1,
    Http = 2,
    Local = 3
};

using CloudProtocol = CloudTransportType;

inline const char* cloudTransportTypeName(CloudProtocol type) {
    switch (type) {
    case CloudProtocol::Mqtt: return "Mqtt";
    case CloudProtocol::WebSocket: return "WebSocket";
    case CloudProtocol::Http: return "Http";
    case CloudProtocol::Local: return "Local";
    }
    return "Unknown";
}

inline const char* cloudProtocolName(CloudProtocol type) {
    return cloudTransportTypeName(type);
}

struct CloudTransportConfig {
    CloudProtocol type = CloudProtocol::Local;
    std::string endpoint;
    std::string topic;
    std::map<std::string, std::string> headers;
    int timeoutMs = 5000;
    bool enableTls = false;
    std::uint8_t qos = 0;
    std::uint16_t maxInFlight = 64;
    std::size_t maxQueuedPublishes = 4096;
    int ackTimeoutMs = 1000;
    std::string persistDirectory;
};

struct CloudTransportStats {
    std::uint64_t accepted = 0;
    std::uint64_t rejected = 0;
    std::uint64_t published = 0;
    std::uint64_t acked = 0;
    std::uint64_t retransmitted = 0;
    std::uint64_t received = 0;
    std::uint64_t rateLimited = 0;
    std::uint64_t persisted = 0;
    std::uint64_t expired = 0;
    std::size_t queued = 0;
    std::size_t inFlight = 0;
    bool healthy = false;
    double latencyMs = 0.0;
};

struct CloudPublishResult {
    bool accepted = false;
    ErrorCode error = ErrorCode::InternalError;
    std::string message;
    bool ok() const { return accepted && error == ErrorCode::Ok; }
};

using CloudMessageHandler =
    std::function<void(const std::string& topic, const Bytes& payload)>;
using CloudErrorHandler = std::function<void(const std::string& message)>;

class ICloudTransport {
public:
    virtual ~ICloudTransport() = default;

    virtual CloudProtocol protocol() const = 0;
    virtual VoidResult connect() = 0;
    virtual VoidResult disconnect() = 0;

    virtual CloudPublishResult publish(const std::string& envelopeId,
                                       const Bytes& payload) = 0;
    virtual CloudPublishResult publishTo(const std::string& topic,
                                         const std::string& envelopeId,
                                         const Bytes& payload);
    virtual bool subscribe(const std::string& topicPrefix,
                           CloudMessageHandler handler) = 0;
    virtual void close() = 0;

    virtual bool healthy() const = 0;
    virtual double latencyMs() const = 0;
    virtual CloudTransportStats stats() const {
        CloudTransportStats result;
        result.healthy = healthy();
        result.latencyMs = latencyMs();
        return result;
    }

    CloudProtocol transportType() const { return protocol(); }
};

class LoopbackCloudTransport final : public ICloudTransport {
public:
    CloudProtocol protocol() const override { return CloudProtocol::Local; }
    VoidResult connect() override;
    VoidResult disconnect() override;

    CloudPublishResult publish(const std::string& envelopeId,
                               const Bytes& payload) override;
    CloudPublishResult publishTo(const std::string& topic,
                                 const std::string& envelopeId,
                                 const Bytes& payload) override;
    bool subscribe(const std::string& topicPrefix,
                   CloudMessageHandler handler) override;
    void close() override;
    bool healthy() const override;
    double latencyMs() const override;

private:
    mutable std::mutex mutex_;
    std::vector<std::pair<std::string, CloudMessageHandler>> subscribers_;
    std::atomic<bool> connected_{false};
    std::atomic<double> latencyMs_{0.0};
};

class HttpCloudTransportPrivate;

class HttpCloudTransport final : public QObject, public ICloudTransport {
public:
    explicit HttpCloudTransport(CloudTransportConfig config,
                                QObject* parent = nullptr);
    ~HttpCloudTransport() override;

    CloudProtocol protocol() const override { return CloudProtocol::Http; }
    VoidResult connect() override;
    VoidResult disconnect() override;

    CloudPublishResult publish(const std::string& envelopeId,
                               const Bytes& payload) override;
    bool subscribe(const std::string&, CloudMessageHandler) override;
    void close() override;
    bool healthy() const override;
    double latencyMs() const override;

private:
    std::unique_ptr<HttpCloudTransportPrivate> d_;
};

class MqttCloudTransportPrivate;

class MqttCloudTransport final : public QObject, public ICloudTransport {
public:
    explicit MqttCloudTransport(CloudTransportConfig config,
                                QObject* parent = nullptr);
    ~MqttCloudTransport() override;

    CloudProtocol protocol() const override { return CloudProtocol::Mqtt; }
    VoidResult connect() override;
    VoidResult disconnect() override;

    CloudPublishResult publish(const std::string& envelopeId,
                               const Bytes& payload) override;
    CloudPublishResult publishTo(const std::string& topic,
                                 const std::string& envelopeId,
                                 const Bytes& payload) override;
    bool subscribe(const std::string& topicPrefix,
                   CloudMessageHandler handler) override;
    void close() override;
    bool healthy() const override;
    double latencyMs() const override;
    CloudTransportStats stats() const override;

private:
    CloudPublishResult publishOnTopic(const std::string& topic,
                                      const std::string& envelopeId,
                                      const Bytes& payload);

    std::unique_ptr<MqttCloudTransportPrivate> d_;
};

class WebSocketCloudTransportPrivate;

class WebSocketCloudTransport final : public QObject, public ICloudTransport {
public:
    explicit WebSocketCloudTransport(CloudTransportConfig config,
                                     QObject* parent = nullptr);
    ~WebSocketCloudTransport() override;

    CloudProtocol protocol() const override { return CloudProtocol::WebSocket; }
    VoidResult connect() override;
    VoidResult disconnect() override;

    CloudPublishResult publish(const std::string& envelopeId,
                               const Bytes& payload) override;
    bool subscribe(const std::string& topicPrefix,
                   CloudMessageHandler handler) override;
    void close() override;
    bool healthy() const override;
    double latencyMs() const override;
    CloudTransportStats stats() const override;

private:
    std::unique_ptr<WebSocketCloudTransportPrivate> d_;
};

class WebSocketCloudServerPrivate;

class WebSocketCloudServer final : public QObject {
public:
    explicit WebSocketCloudServer(QObject* parent = nullptr);
    ~WebSocketCloudServer() override;

    bool listen(const std::string& host, quint16 port,
                std::size_t maxClients);
    quint16 serverPort() const;
    int clientCount() const;
    std::size_t maxClientCount() const;

    bool publish(const std::string& topic, const Bytes& payload);
    void setDataHandler(CloudMessageHandler handler);
    void setErrorHandler(CloudErrorHandler handler);
    void setMaxFrameBytes(quint32 maxBytes);
    void close();
    bool healthy() const;
    double latencyMs() const;
    CloudTransportStats stats() const;

private:
    std::unique_ptr<WebSocketCloudServerPrivate> d_;
};

class UnsupportedCloudTransport final : public ICloudTransport {
public:
    explicit UnsupportedCloudTransport(CloudProtocol type,
                                       std::string reason = {});

    CloudProtocol protocol() const override { return type_; }
    VoidResult connect() override;
    VoidResult disconnect() override;
    CloudPublishResult publish(const std::string&, const Bytes&) override;
    bool subscribe(const std::string&, CloudMessageHandler) override;
    void close() override;
    bool healthy() const override;
    double latencyMs() const override;

private:
    CloudProtocol type_;
    std::string reason_;
};

class TransportSelector final : public ICloudTransport {
public:
    TransportSelector(std::shared_ptr<ICloudTransport> primary,
                      std::shared_ptr<ICloudTransport> fallback = nullptr);

    CloudProtocol protocol() const override;
    VoidResult connect() override;
    VoidResult disconnect() override;
    CloudPublishResult publish(const std::string& envelopeId,
                               const Bytes& payload) override;
    CloudPublishResult publishTo(const std::string& topic,
                                 const std::string& envelopeId,
                                 const Bytes& payload) override;
    bool subscribe(const std::string& topicPrefix,
                   CloudMessageHandler handler) override;
    void close() override;
    bool healthy() const override;
    double latencyMs() const override;

    ICloudTransport* active() const;

private:
    std::shared_ptr<ICloudTransport> primary_;
    std::shared_ptr<ICloudTransport> fallback_;
    mutable std::mutex mutex_;
};

std::shared_ptr<ICloudTransport> createCloudTransport(
    const CloudTransportConfig& config);

} // namespace sc
