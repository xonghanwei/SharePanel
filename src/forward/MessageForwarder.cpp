#include "SharePanel/Forward/MessageForwarder.h"

#include <algorithm>
#include <chrono>
#include <cstddef>

namespace sc::forward {
namespace {

constexpr std::uint64_t kFnvOffset = 1469598103934665603ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;
constexpr std::size_t kMaxForwardBytes = 16u * 1024u * 1024u;

class FingerprintBuilder {
public:
    void feedByte(std::uint8_t value) {
        value_ ^= value;
        value_ *= kFnvPrime;
    }

    template <typename T>
    void feedLe(T value) {
        static_assert(std::is_unsigned_v<T>, "unsigned types only");
        for (std::size_t i = 0; i < sizeof(T); ++i) {
            feedByte(static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu));
        }
    }

    void feedBytes(const Bytes& data) {
        for (std::uint8_t byte : data) {
            feedByte(byte);
        }
    }

    Bytes finish() const {
        Bytes out(8, 0);
        for (std::size_t i = 0; i < out.size(); ++i) {
            out[i] = static_cast<std::uint8_t>((value_ >> (i * 8)) & 0xFFu);
        }
        return out;
    }

private:
    std::uint64_t value_ = kFnvOffset;
};

} // namespace

std::uint64_t SystemForwardClock::nowUs() const {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::uint64_t AtomicSequenceAllocator::next() {
    return value_.fetch_add(1) + 1;
}

std::uint64_t AtomicSequenceAllocator::current() const {
    return value_.load();
}

LastMessageRecord InMemoryLastMessageStore::last() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_;
}

void InMemoryLastMessageStore::replace(const LastMessageRecord& record) {
    std::lock_guard<std::mutex> lock(mutex_);
    last_ = record;
}

Bytes StableBodyComparator::fingerprint(const Message& message) const {
    FingerprintBuilder builder;

    builder.feedLe<std::uint8_t>(message.header.type);
    builder.feedLe<std::uint8_t>(message.header.delivery);
    builder.feedLe<std::uint8_t>(message.header.qos);
    builder.feedLe<std::uint8_t>(message.header.priority);
    builder.feedLe<std::uint16_t>(message.header.flags);
    builder.feedLe<std::uint32_t>(message.header.targetId);
    builder.feedLe<std::uint32_t>(message.header.groupId);
    builder.feedLe<std::uint32_t>(message.header.messageId);
    builder.feedLe<std::uint32_t>(message.header.deadlineDeltaUs);
    builder.feedLe<std::uint32_t>(message.destination.destinationId);

    builder.feedLe<std::uint8_t>(message.businessPayload.header.encoding);
    builder.feedLe<std::uint8_t>(message.businessPayload.header.compression);
    builder.feedLe<std::uint8_t>(message.businessPayload.header.encryption);
    builder.feedLe<std::uint16_t>(message.businessPayload.header.flags);
    builder.feedLe<std::uint16_t>(static_cast<std::uint16_t>(
        message.businessPayload.sections.size()));

    for (const auto& section : message.businessPayload.sections) {
        builder.feedLe<std::uint16_t>(section.header.tag);
        builder.feedLe<std::uint16_t>(section.header.flags);
        builder.feedLe<std::uint32_t>(static_cast<std::uint32_t>(section.value.size()));
        builder.feedBytes(section.value);
    }

    return builder.finish();
}

CompareResult StableBodyComparator::compare(const Bytes& candidateFingerprint,
                                            std::uint32_t candidateSource,
                                            const LastMessageRecord& last) const {
    CompareResult result;
    if (last.empty) {
        return result;
    }

    if (candidateFingerprint == last.comparisonFingerprint) {
        if (candidateSource == last.sourceClientId) {
            result.verdict = CompareVerdict::Duplicate;
            result.reason = ForwardReason::DuplicateLastBody;
        } else {
            result.verdict = CompareVerdict::Suspicious;
            result.reason = ForwardReason::SameBodyDifferentSource;
        }
    }
    return result;
}

ServerMessageNormalizer::ServerMessageNormalizer(
    std::shared_ptr<ProtocolCodec> codec)
    : codec_(std::move(codec)) {}

Result<Bytes> ServerMessageNormalizer::normalize(const Message& message,
                                                 std::uint64_t serverSeq,
                                                 std::uint64_t serverReceiveUs) const {
    if (!codec_) {
        return {ErrorCode::InternalError, {}};
    }

    Message normalized = message;
    normalized.header.seq = serverSeq;
    normalized.header.timestampUs = serverReceiveUs;
    normalized.header.messageId = static_cast<std::uint32_t>(serverSeq);
    normalized.header.headerCrc = 0;
    normalized.header.payloadCrc = 0;
    return codec_->encodeFullMessage(normalized);
}

FunctionalTargetProvider::FunctionalTargetProvider(SnapshotFn fn)
    : fn_(std::move(fn)) {}

std::vector<Endpoint> FunctionalTargetProvider::snapshot() const {
    return fn_ ? fn_() : std::vector<Endpoint>{};
}

FunctionalBroadcaster::FunctionalBroadcaster(BroadcastFn fn)
    : fn_(std::move(fn)) {}

std::vector<SendOutcome> FunctionalBroadcaster::broadcast(
    const std::vector<Endpoint>& targets,
    const Bytes& wireMessage) {
    return fn_ ? fn_(targets, wireMessage) : std::vector<SendOutcome>{};
}

MessageForwarder::MessageForwarder(
    std::shared_ptr<IForwardClock> clock,
    std::shared_ptr<ISequenceAllocator> allocator,
    std::shared_ptr<ILastMessageStore> store,
    std::shared_ptr<IBodyComparator> comparator,
    std::shared_ptr<IMessageNormalizer> normalizer,
    std::shared_ptr<IForwardTargetProvider> targetProvider,
    std::shared_ptr<IBroadcaster> broadcaster)
    : clock_(std::move(clock)),
      allocator_(std::move(allocator)),
      store_(std::move(store)),
      comparator_(std::move(comparator)),
      normalizer_(std::move(normalizer)),
      targetProvider_(std::move(targetProvider)),
      broadcaster_(std::move(broadcaster)) {}

ForwardReason MessageForwarder::validateInput(const ForwardInput& input) const {
    if (input.sourceClientId == 0 || input.decodedMessage.header.senderId != input.sourceClientId) {
        return ForwardReason::UnknownSource;
    }
    if (input.clientWireMessage.empty() || input.decodedMessage.businessPayload.sections.empty()) {
        return ForwardReason::MalformedMessage;
    }
    if (input.clientWireMessage.size() > kMaxForwardBytes) {
        return ForwardReason::OversizedMessage;
    }
    return ForwardReason::None;
}

ForwardOutput MessageForwarder::forward(const ForwardInput& input) {
    ForwardOutput output;

    if (!clock_ || !allocator_ || !store_ || !comparator_ ||
        !normalizer_ || !targetProvider_ || !broadcaster_) {
        output.status = ForwardStatus::Failed;
        output.reason = ForwardReason::InternalError;
        return output;
    }

    const ForwardReason validation = validateInput(input);
    if (validation != ForwardReason::None) {
        output.status = ForwardStatus::RejectedInvalid;
        output.reason = validation;
        return output;
    }

    const std::uint64_t ingressUs = input.ingressUs != 0
                                        ? input.ingressUs
                                        : clock_->nowUs();
    const Bytes fingerprint = comparator_->fingerprint(input.decodedMessage);
    output.comparisonFingerprint = fingerprint;

    std::lock_guard<std::mutex> lock(mutex_);

    const LastMessageRecord last = store_->last();
    const CompareResult comparison =
        comparator_->compare(fingerprint, input.sourceClientId, last);
    if (comparison.verdict == CompareVerdict::Duplicate) {
        output.status = ForwardStatus::SuppressedDuplicate;
        output.reason = comparison.reason;
        return output;
    }
    if (comparison.verdict == CompareVerdict::Suspicious) {
        output.status = ForwardStatus::RejectedAnomaly;
        output.reason = comparison.reason;
        return output;
    }

    const std::uint64_t candidateSeq = allocator_->current() + 1;
    const std::uint64_t serverReceiveUs = std::max(ingressUs, lastReceiveUs_);

    auto normalized = normalizer_->normalize(input.decodedMessage,
                                             candidateSeq,
                                             serverReceiveUs);
    if (!normalized.ok()) {
        output.status = ForwardStatus::Failed;
        output.reason = ForwardReason::InternalError;
        return output;
    }

    const std::uint64_t serverSeq = allocator_->next();
    if (serverSeq != candidateSeq) {
        output.status = ForwardStatus::Failed;
        output.reason = ForwardReason::SequenceGap;
        return output;
    }

    LastMessageRecord record;
    record.empty = false;
    record.serverSeq = serverSeq;
    record.serverReceiveUs = serverReceiveUs;
    record.sourceClientId = input.sourceClientId;
    record.comparisonFingerprint = fingerprint;
    record.normalizedBody = normalized.value;
    store_->replace(record);
    lastReceiveUs_ = serverReceiveUs;

    output.serverSeq = serverSeq;
    output.serverReceiveUs = serverReceiveUs;
    output.forwardedWireMessage = normalized.value;
    output.targets = targetProvider_->snapshot();

    const auto outcomes = broadcaster_->broadcast(output.targets,
                                                  output.forwardedWireMessage);
    output.sendOutcomes = outcomes;

    const bool allAccepted = std::all_of(outcomes.begin(), outcomes.end(),
                                         [](const SendOutcome& outcome) {
                                             return outcome.accepted;
                                         });
    output.status = allAccepted ? ForwardStatus::Forwarded
                                : ForwardStatus::ForwardedPartial;
    output.reason = allAccepted ? ForwardReason::None
                                : ForwardReason::BroadcastFailed;
    return output;
}

} // namespace sc::forward
