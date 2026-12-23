#include "SharePanel/Core/BodyGuardValidator.h"

#include <cstring>

namespace sc {

Bytes BodyGuardValidator::makeGuard() const {
    MessageBodyGuard guard;
    Bytes out(sizeof(guard));
    std::memcpy(out.data(), &guard, sizeof(guard));
    return out;
}

bool BodyGuardValidator::validate(const MessageBodyGuard& guard) const {
    return std::memcmp(guard.magic, kBodyGuardMagic, 4) == 0 &&
           std::memcmp(guard.endianMark, kBodyEndianMark, 4) == 0;
}

} // namespace sc
