#include "SharePanel/Core/MessageFragmenter.h"

#include <algorithm>
#include <utility>

namespace sc {

MessageFragmenter::MessageFragmenter(std::shared_ptr<IProtocolCodec> codec)
    : codec_(std::move(codec)) {}

Result<std::vector<Message>> MessageFragmenter::fragment(const Message& message,
                                                         std::size_t maxFragmentPayload) {
    if (!codec_ || maxFragmentPayload == 0) {
        return {ErrorCode::InvalidPayload, {}};
    }

    auto encoded = codec_->encodeFullMessage(message);
    if (!encoded.ok()) {
        return {encoded.error, {}};
    }

    const Bytes& datagram = encoded.value;
    const std::size_t count =
        (datagram.size() + maxFragmentPayload - 1) / maxFragmentPayload;

    std::vector<Message> fragments;
    fragments.reserve(count);

    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t offset = i * maxFragmentPayload;
        const std::size_t length = std::min(maxFragmentPayload, datagram.size() - offset);

        Message fragment;
        fragment.header = message.header;
        fragment.header.flags |= FlagFragmented;
        fragment.header.fragmentIndex = static_cast<std::uint16_t>(i);
        fragment.header.fragmentCount = static_cast<std::uint16_t>(count);
        fragment.header.fragmentOffset = static_cast<std::uint32_t>(offset);
        fragment.header.wireLen = static_cast<std::uint32_t>(
            datagram.size() - sizeof(MessageHeader));
        fragment.header.payloadCrc = 0;
        fragment.wirePayload.assign(datagram.begin() + static_cast<std::ptrdiff_t>(offset),
                                    datagram.begin() + static_cast<std::ptrdiff_t>(offset + length));
        fragments.push_back(std::move(fragment));
    }

    return {ErrorCode::Ok, fragments};
}

} // namespace sc
