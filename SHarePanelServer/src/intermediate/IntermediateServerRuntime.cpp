#include "SharePanel/Intermediate/IntermediateServerRuntime.h"

#include <atomic>
#include <utility>

#include <QByteArray>

#include "SharePanel/Core/ProtocolCodec.h"
#include "SharePanel/Intermediate/ExchangeHandler.h"
#include "SharePanel/Intermediate/ExchangeUplink.h"
#include "SharePanel/Intermediate/IntermediateGroupProtocol.h"
#include "SharePanel/Net/TcpControlChannel.h"

namespace sc::intermediate {
namespace {

Bytes qByteArrayToBytes(const QByteArray& bytes) {
    return Bytes(bytes.begin(), bytes.end());
}

QByteArray bytesToQByteArray(const Bytes& bytes) {
    return QByteArray(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<qsizetype>(bytes.size()));
}

} // namespace

IntermediateServerRuntime::IntermediateServerRuntime(
    std::shared_ptr<TcpServerChannel> server,
    std::uint32_t groupId)
    : server_(std::move(server)), groupId_(groupId) {}

void IntermediateServerRuntime::setGroupProtocol(
    std::shared_ptr<IntermediateGroupProtocol> protocol) {
    protocol_ = std::move(protocol);
}

void IntermediateServerRuntime::setExchangeHandler(
    std::shared_ptr<ExchangeHandler> handler) {
    exchangeHandler_ = std::move(handler);
}

void IntermediateServerRuntime::setUplinkDataObserver(TcpDataHandler handler) {
    uplinkDataObserver_ = std::move(handler);
}

void IntermediateServerRuntime::noteUplinkData(const Bytes& body,
                                               const std::string& senderGuid) {
    if (uplinkDataObserver_) {
        uplinkDataObserver_(0, bytesToQByteArray(body));
    }
}

void IntermediateServerRuntime::noteGroupDelivery(bool ok) {
    if (ok) {
        groupDeliveries_.fetch_add(1);
    } else {
        groupDeliveryFailures_.fetch_add(1);
    }
}

void IntermediateServerRuntime::noteUplinkPublished() {
    uplinkPublished_.fetch_add(1);
}

void IntermediateServerRuntime::noteUplinkRejected() {
    uplinkRejected_.fetch_add(1);
}

void IntermediateServerRuntime::noteUplinkFailed() {
    uplinkFailed_.fetch_add(1);
}

IntermediateServerRuntime::Stats IntermediateServerRuntime::stats() const {
    Stats out;
    out.groupId = groupId_;
    if (server_) {
        out.clientCount = server_->clientCount();
        out.maxClientCount = server_->maxClientCount();
    }
    if (protocol_) {
        out.memberCount = protocol_->registry().size();
    }
    out.groupDeliveries = groupDeliveries_.load();
    out.groupDeliveryFailures = groupDeliveryFailures_.load();
    out.uplinkPublished = uplinkPublished_.load();
    out.uplinkRejected = uplinkRejected_.load();
    out.uplinkFailed = uplinkFailed_.load();
    out.uplinkConnected = uplinkConnected_.load();
    if (exchangeHandler_) {
        const auto uplink = exchangeHandler_->uplink();
        if (uplink) {
            const auto uplinkStats = uplink->stats();
            out.uplinkPublished = uplinkStats.published;
            out.uplinkRejected = uplinkStats.rejected;
            out.uplinkFailed = uplinkStats.failed;
            out.uplinkAccepted = uplinkStats.accepted;
            out.uplinkRateLimited = uplinkStats.rateLimited;
            out.uplinkInvalid = uplinkStats.invalid;
            out.uplinkQueueFull = uplinkStats.queueFull;
            out.uplinkPending = uplinkStats.pending;
            out.uplinkConnected = uplinkStats.connected;
        }
    }
    return out;
}

bool IntermediateServerRuntime::sendTo(std::uint64_t clientId,
                                       const Bytes& payload) {
    return server_ && server_->sendToClient(static_cast<quint64>(clientId),
                                            bytesToQByteArray(payload));
}

bool IntermediateServerRuntime::broadcast(const Bytes& payload) {
    return server_ && server_->broadcast(bytesToQByteArray(payload));
}

void IntermediateServerRuntime::close() {
    if (exchangeHandler_) {
        exchangeHandler_->close();
    }
    if (server_) {
        server_->close();
    }
}

void IntermediateServerRuntime::notifyOffline(
    std::function<void(bool ok, const std::string& error)> handler) {
    if (!exchangeHandler_) {
        if (handler) {
            handler(true, "the uplink is disabled");
        }
        return;
    }
    const auto uplink = exchangeHandler_->uplink();
    if (!uplink) {
        if (handler) {
            handler(true, "the uplink is disabled");
        }
        return;
    }
    uplink->notifyOffline(std::move(handler));
}

} // namespace sc::intermediate
