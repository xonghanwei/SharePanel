#pragma once

#include <memory>

#include "SharePanel/Core/Interfaces.h"

namespace sc {

class ProtocolCodec final : public IProtocolCodec {
public:
    ProtocolCodec();

    Result<Bytes> encodeHeader(const MessageHeader& header) const override;
    Result<MessageHeader> decodeHeader(const Bytes& data) const override;
    Result<Bytes> encodeMessageBody(const MessageDestination& destination,
                                    const Bytes& wirePayload) const override;
    Result<std::pair<MessageDestination, Bytes>> decodeMessageBody(
        const Bytes& body) const override;
    Result<Bytes> encodeFullMessage(const Message& message) const override;
    Result<Message> decodeFullMessage(const Bytes& datagram) const override;

    void setBodyGuardValidator(std::shared_ptr<IBodyGuardValidator> validator);
    void setBusinessPayloadCodec(std::shared_ptr<IBusinessPayloadCodec> codec);

private:
    std::shared_ptr<IBodyGuardValidator> guardValidator_;
    std::shared_ptr<IBusinessPayloadCodec> payloadCodec_;
};

} // namespace sc
