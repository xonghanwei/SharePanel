#pragma once

#include <map>
#include <memory>

#include "SharePanel/Core/Interfaces.h"

namespace sc {

class MessageReassembler final : public IReassembler {
public:
    explicit MessageReassembler(std::shared_ptr<IProtocolCodec> codec);

    Result<Message> addFragment(const Message& fragment) override;
    void cleanupExpired(std::uint64_t nowUs) override;

private:
    struct Context {
        std::map<std::size_t, Bytes> chunks;
        std::size_t expectedSize = 0;
        std::uint16_t fragmentCount = 0;
        std::uint64_t updatedUs = 0;
    };

    std::shared_ptr<IProtocolCodec> codec_;
    std::map<std::uint64_t, Context> contexts_;
};

} // namespace sc
