#pragma once

#include <cstddef>
#include <functional>
#include <utility>
#include <vector>

#include "SharePanel/Core/Message.h"
#include "SharePanel/Core/Types.h"

namespace sc {

class IBodyGuardValidator {
public:
    virtual ~IBodyGuardValidator() = default;
    virtual Bytes makeGuard() const = 0;
    virtual bool validate(const MessageBodyGuard& guard) const = 0;
};

class IDestinationFilter {
public:
    virtual ~IDestinationFilter() = default;
    virtual bool accepts(const MessageDestination& destination,
                         const ReceiverContext& receiver) const = 0;
};

class IBusinessPayloadCodec {
public:
    virtual ~IBusinessPayloadCodec() = default;
    virtual Result<Bytes> encode(const BusinessPayload& payload) const = 0;
    virtual Result<BusinessPayload> decode(const Bytes& wirePayload) const = 0;
    virtual Result<Bytes> encodeSections(const BusinessPayload& payload) const = 0;
    virtual Result<BusinessPayload> decodeSections(const Bytes& sectionsWire) const = 0;
};

class IProtocolCodec {
public:
    virtual ~IProtocolCodec() = default;
    virtual Result<Bytes> encodeHeader(const MessageHeader& header) const = 0;
    virtual Result<MessageHeader> decodeHeader(const Bytes& data) const = 0;
    virtual Result<Bytes> encodeMessageBody(const MessageDestination& destination,
                                            const Bytes& wirePayload) const = 0;
    virtual Result<std::pair<MessageDestination, Bytes>> decodeMessageBody(
        const Bytes& body) const = 0;
    virtual Result<Bytes> encodeFullMessage(const Message& message) const = 0;
    virtual Result<Message> decodeFullMessage(const Bytes& datagram) const = 0;
};

class IFragmenter {
public:
    virtual ~IFragmenter() = default;
    virtual Result<std::vector<Message>> fragment(const Message& message,
                                                  std::size_t maxFragmentPayload) = 0;
};

class IReassembler {
public:
    virtual ~IReassembler() = default;
    virtual Result<Message> addFragment(const Message& fragment) = 0;
    virtual void cleanupExpired(std::uint64_t nowUs) = 0;
};

class IFlowController {
public:
    virtual ~IFlowController() = default;
    virtual bool acquire(std::size_t bytes) = 0;
    virtual void release(std::size_t bytes) = 0;
};

class IMetricsCollector {
public:
    virtual ~IMetricsCollector() = default;
    virtual void onRx(std::uint64_t bytes) = 0;
    virtual void onTx(std::uint64_t bytes) = 0;
    virtual void onDrop(const std::string& reason) = 0;
    virtual std::uint64_t rxBytes() const = 0;
    virtual std::uint64_t txBytes() const = 0;
    virtual std::uint64_t dropped() const = 0;
};

} // namespace sc
