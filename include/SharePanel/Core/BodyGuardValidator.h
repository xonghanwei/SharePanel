#pragma once

#include "SharePanel/Core/Interfaces.h"

namespace sc {

class BodyGuardValidator final : public IBodyGuardValidator {
public:
    Bytes makeGuard() const override;
    bool validate(const MessageBodyGuard& guard) const override;
};

} // namespace sc
