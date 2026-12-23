#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "SharePanel/Core/Types.h"
#include "SharePanel/Intermediate/ExchangeUplink.h"

namespace sc::intermediate {

class IntermediateGroupProtocol;

// Delivers the answer of an exchange request back to the member.
using ExchangeResponseSink =
    std::function<void(std::uint64_t clientId, const Bytes& wire)>;

// Handles the `group.exchange.publish.req` of the members of the served
// group.
//
// The request is answered synchronously for the member: a rejected request
// is answered immediately, an accepted request is answered as soon as the
// central server replied. The identity of the member is always taken from
// the session of the connection, never from the request itself.
class ExchangeHandler final {
public:
    ExchangeHandler(std::shared_ptr<IntermediateGroupProtocol> protocol,
                    std::shared_ptr<ExchangeUplink> uplink,
                    std::uint32_t groupId);

    // Returns true when the frame was an exchange publish request and has
    // been consumed by this handler.
    bool handle(std::uint64_t clientId, const Bytes& request,
                const ExchangeResponseSink& sink);

    // Closes the uplink towards the central server.
    void close();

    std::shared_ptr<ExchangeUplink> uplink() const { return uplink_; }

private:
    static void answer(std::uint64_t clientId, std::uint64_t requestId,
                       const ExchangePublishResult& result,
                       const ExchangeResponseSink& sink);

    std::shared_ptr<IntermediateGroupProtocol> protocol_;
    std::shared_ptr<ExchangeUplink> uplink_;
    std::uint32_t groupId_ = 0;
};

} // namespace sc::intermediate
