#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "SharePanel/Core/Types.h"
#include "SharePanel/Net/TcpControlChannel.h"

namespace sc::intermediate {

class ExchangeHandler;
class IntermediateGroupProtocol;

// Runtime state of a single intermediate server process.
//
// An intermediate server (中间服务器) serves exactly one group. It is the
// group server of that group (分组服务器 = 中间服务器, one and the same
// process). It is created by the upper server with the group information and
// it does not authenticate anybody: the upper server authenticates the
// clients and dispatches them here.
class IntermediateServerRuntime final {
public:
    IntermediateServerRuntime(std::shared_ptr<TcpServerChannel> server,
                              std::uint32_t groupId);

    void setGroupProtocol(std::shared_ptr<IntermediateGroupProtocol> protocol);
    std::shared_ptr<IntermediateGroupProtocol> groupProtocol() const {
        return protocol_;
    }

    // The handler of the cross group uplink; it is absent when the uplink is
    // disabled.
    void setExchangeHandler(std::shared_ptr<ExchangeHandler> handler);
    std::shared_ptr<ExchangeHandler> exchangeHandler() const {
        return exchangeHandler_;
    }

    // Non-overriding observer for business payloads delivered by the upper
    // server to this group server itself (`group.data.deliver`).
    void setUplinkDataObserver(TcpDataHandler handler);
    void noteUplinkData(const Bytes& body, const std::string& senderGuid);

    void noteGroupDelivery(bool ok);
    void noteUplinkPublished();
    void noteUplinkRejected();
    void noteUplinkFailed();

    struct Stats {
        std::uint32_t groupId = 0;
        std::size_t clientCount = 0;
        std::size_t maxClientCount = 0;
        // Members that joined this intermediate server.
        std::size_t memberCount = 0;
        std::uint64_t groupDeliveries = 0;
        std::uint64_t groupDeliveryFailures = 0;
        std::uint64_t uplinkPublished = 0;
        std::uint64_t uplinkRejected = 0;
        std::uint64_t uplinkFailed = 0;
        std::uint64_t uplinkAccepted = 0;
        std::uint64_t uplinkRateLimited = 0;
        std::uint64_t uplinkInvalid = 0;
        std::uint64_t uplinkQueueFull = 0;
        std::size_t uplinkPending = 0;
        bool uplinkConnected = false;
    };

    Stats stats() const;

    bool sendTo(std::uint64_t clientId, const Bytes& payload);
    bool broadcast(const Bytes& payload);
    void close();

    // Tells the upper server that this instance goes offline on purpose, so
    // that it stops dispatching new members to it. The handler is invoked
    // exactly once; without an uplink the instance has nothing to announce.
    void notifyOffline(std::function<void(bool ok, const std::string& error)> handler);

    TcpServerChannel* raw() const { return server_.get(); }

private:
    std::shared_ptr<TcpServerChannel> server_;
    std::shared_ptr<IntermediateGroupProtocol> protocol_;
    std::shared_ptr<ExchangeHandler> exchangeHandler_;
    TcpDataHandler uplinkDataObserver_;
    std::uint32_t groupId_ = 0;

    std::atomic<std::uint64_t> groupDeliveries_{0};
    std::atomic<std::uint64_t> groupDeliveryFailures_{0};
    std::atomic<std::uint64_t> uplinkPublished_{0};
    std::atomic<std::uint64_t> uplinkRejected_{0};
    std::atomic<std::uint64_t> uplinkFailed_{0};
    std::atomic<bool> uplinkConnected_{false};
};

} // namespace sc::intermediate
