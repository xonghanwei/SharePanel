#pragma once

#include <memory>

#include "SharePanel/Core/Interfaces.h"

namespace sc {

class MessageFragmenter final : public IFragmenter {
public:
    explicit MessageFragmenter(std::shared_ptr<IProtocolCodec> codec);

    Result<std::vector<Message>> fragment(const Message& message,
                                          std::size_t maxFragmentPayload) override;

private:
    std::shared_ptr<IProtocolCodec> codec_;
};

} // namespace sc
