#pragma once

#include "SharePanel/Core/Interfaces.h"

namespace sc {

class BusinessPayloadCodec final : public IBusinessPayloadCodec {
public:
    Result<Bytes> encode(const BusinessPayload& payload) const override;
    Result<BusinessPayload> decode(const Bytes& wirePayload) const override;
    Result<Bytes> encodeSections(const BusinessPayload& payload) const override;
    Result<BusinessPayload> decodeSections(const Bytes& sectionsWire) const override;

    static BusinessPayload makeSimple(const Bytes& body,
                                      PayloadEncoding encoding = PayloadEncoding::Cbor);
};

} // namespace sc
