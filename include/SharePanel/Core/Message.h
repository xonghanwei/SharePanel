#pragma once

#include "SharePanel/Core/MessageHeader.h"
#include "SharePanel/Core/MessageBodyGuard.h"
#include "SharePanel/Core/MessageDestination.h"
#include "SharePanel/Core/BusinessPayload.h"

namespace sc {

struct Message {
    MessageHeader header;
    MessageBodyGuard guard;
    MessageDestination destination;
    Bytes wirePayload;
    Bytes logicalPayload;
    BusinessPayload businessPayload;
};

struct ReceiverContext {
    std::uint32_t localClientId = 0;
    std::vector<std::uint32_t> scopeIds;
};

} // namespace sc
