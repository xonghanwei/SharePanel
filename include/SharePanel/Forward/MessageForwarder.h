#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "SharePanel/Core/Message.h"
#include "SharePanel/Core/ProtocolCodec.h"
#include "SharePanel/Core/Types.h"

namespace sc::forward {

enum class ForwardStatus {
    Forwarded,
    ForwardedPartial,
    SuppressedDuplicate,
    RejectedInvalid,
    RejectedAnomaly,
    Deferred,
    Failed
};

enum class ForwardReason {
    None,
    MalformedMessage,
    ChecksumFailed,
    MissingRequiredField,
    OversizedMessage,
    UnknownSource,
    DuplicateLastBody,
    SameBodyDifferentSource,
    SequenceGap,
    TimestampRegression,
    QueueFull,
    BroadcastFailed,
    InternalError
};

inline const char* forwardStatusName(ForwardStatus status) {
    switch (status) {
    case ForwardStatus::Forwarded: return "Forwarded";
    case ForwardStatus::ForwardedPartial: return "ForwardedPartial";
    case ForwardStatus::SuppressedDuplicate: return "SuppressedDuplicate";
    case ForwardStatus::RejectedInvalid: return "RejectedInvalid";
    case ForwardStatus::RejectedAnomaly: return "RejectedAnomaly";
    case ForwardStatus::Deferred: return "Deferred";
    case ForwardStatus::Failed: return "Failed";
    }
    return "Unknown";
}

inline const char* forwardReasonName(ForwardReason reason) {
    switch (reason) {
    case ForwardReason::None: return "None";
    case ForwardReason::MalformedMessage: return "MalformedMessage";
    case ForwardReason::ChecksumFailed: return "ChecksumFailed";
    case ForwardReason::MissingRequiredField: return "MissingRequiredField";
    case ForwardReason::OversizedMessage: return "OversizedMessage";
    case ForwardReason::UnknownSource: return "UnknownSource";
    case ForwardReason::DuplicateLastBody: return "DuplicateLastBody";
    case ForwardReason::SameBodyDifferentSource: return "SameBodyDifferentSource";
    case ForwardReason::SequenceGap: return "SequenceGap";
    case ForwardReason::TimestampRegression: return "TimestampRegression";
    case ForwardReason::QueueFull: return "QueueFull";
    case ForwardReason::BroadcastFailed: return "BroadcastFailed";
    case ForwardReason::InternalError: return "InternalError";
    }
    return "Unknown";
}

struct Endpoint {
    std::string host;
    std::uint16_t port = 0;
};

struct ForwardInput {
    Endpoint sourceEndpoint;
    std::uint32_t sourceClientId = 0;
    std::uint64_t ingressUs = 0;
    Bytes clientWireMessage;
    Message decodedMessage;
};

struct SendOutcome {
    Endpoint target;
    bool accepted = false;
    ForwardReason reason = ForwardReason::None;
};

struct ForwardOutput {
    ForwardStatus status = ForwardStatus::Failed;
    ForwardReason reason = ForwardReason::None;

    std::uint64_t serverSeq = 0;
    std::uint64_t serverReceiveUs = 0;

    Bytes forwardedWireMessage;
    std::vector<Endpoint> targets;
    std::vector<SendOutcome> sendOutcomes;
    Bytes comparisonFingerprint;
};

struct LastMessageRecord {
    bool empty = true;
    std::uint64_t serverSeq = 0;
    std::uint64_t serverReceiveUs = 0;
    std::uint32_t sourceClientId = 0;
    Bytes comparisonFingerprint;
    Bytes normalizedBody;
};

enum class CompareVerdict {
    Accept,
    Duplicate,
    Suspicious
};

struct CompareResult {
    CompareVerdict verdict = CompareVerdict::Accept;
    ForwardReason reason = ForwardReason::None;
};

class IForwardClock {
public:
    virtual ~IForwardClock() = default;
    virtual std::uint64_t nowUs() const = 0;
};

class ISequenceAllocator {
public:
    virtual ~ISequenceAllocator() = default;
    virtual std::uint64_t next() = 0;
    virtual std::uint64_t current() const = 0;
};

class ILastMessageStore {
public:
    virtual ~ILastMessageStore() = default;
    virtual LastMessageRecord last() const = 0;
    virtual void replace(const LastMessageRecord& record) = 0;
};

class IBodyComparator {
public:
    virtual ~IBodyComparator() = default;
    virtual Bytes fingerprint(const Message& message) const = 0;
    virtual CompareResult compare(const Bytes& candidateFingerprint,
                                  std::uint32_t candidateSource,
                                  const LastMessageRecord& last) const = 0;
};

class IMessageNormalizer {
public:
    virtual ~IMessageNormalizer() = default;
    virtual Result<Bytes> normalize(const Message& message,
                                    std::uint64_t serverSeq,
                                    std::uint64_t serverReceiveUs) const = 0;
};

class IForwardTargetProvider {
public:
    virtual ~IForwardTargetProvider() = default;
    virtual std::vector<Endpoint> snapshot() const = 0;
};

class IBroadcaster {
public:
    virtual ~IBroadcaster() = default;
    virtual std::vector<SendOutcome> broadcast(const std::vector<Endpoint>& targets,
                                               const Bytes& wireMessage) = 0;
};

class IMessageForwarder {
public:
    virtual ~IMessageForwarder() = default;
    virtual ForwardOutput forward(const ForwardInput& input) = 0;
};

class SystemForwardClock final : public IForwardClock {
public:
    std::uint64_t nowUs() const override;
};

class AtomicSequenceAllocator final : public ISequenceAllocator {
public:
    std::uint64_t next() override;
    std::uint64_t current() const override;

private:
    std::atomic<std::uint64_t> value_{0};
};

class InMemoryLastMessageStore final : public ILastMessageStore {
public:
    LastMessageRecord last() const override;
    void replace(const LastMessageRecord& record) override;

private:
    mutable std::mutex mutex_;
    LastMessageRecord last_;
};

class StableBodyComparator final : public IBodyComparator {
public:
    Bytes fingerprint(const Message& message) const override;
    CompareResult compare(const Bytes& candidateFingerprint,
                          std::uint32_t candidateSource,
                          const LastMessageRecord& last) const override;
};

class ServerMessageNormalizer final : public IMessageNormalizer {
public:
    explicit ServerMessageNormalizer(std::shared_ptr<ProtocolCodec> codec);

    Result<Bytes> normalize(const Message& message,
                            std::uint64_t serverSeq,
                            std::uint64_t serverReceiveUs) const override;

private:
    std::shared_ptr<ProtocolCodec> codec_;
};

class FunctionalTargetProvider final : public IForwardTargetProvider {
public:
    using SnapshotFn = std::function<std::vector<Endpoint>()>;

    explicit FunctionalTargetProvider(SnapshotFn fn);

    std::vector<Endpoint> snapshot() const override;

private:
    SnapshotFn fn_;
};

class FunctionalBroadcaster final : public IBroadcaster {
public:
    using BroadcastFn =
        std::function<std::vector<SendOutcome>(const std::vector<Endpoint>&, const Bytes&)>;

    explicit FunctionalBroadcaster(BroadcastFn fn);

    std::vector<SendOutcome> broadcast(const std::vector<Endpoint>& targets,
                                       const Bytes& wireMessage) override;

private:
    BroadcastFn fn_;
};

class MessageForwarder final : public IMessageForwarder {
public:
    MessageForwarder(std::shared_ptr<IForwardClock> clock,
                     std::shared_ptr<ISequenceAllocator> allocator,
                     std::shared_ptr<ILastMessageStore> store,
                     std::shared_ptr<IBodyComparator> comparator,
                     std::shared_ptr<IMessageNormalizer> normalizer,
                     std::shared_ptr<IForwardTargetProvider> targetProvider,
                     std::shared_ptr<IBroadcaster> broadcaster);

    ForwardOutput forward(const ForwardInput& input) override;

private:
    ForwardReason validateInput(const ForwardInput& input) const;

    std::shared_ptr<IForwardClock> clock_;
    std::shared_ptr<ISequenceAllocator> allocator_;
    std::shared_ptr<ILastMessageStore> store_;
    std::shared_ptr<IBodyComparator> comparator_;
    std::shared_ptr<IMessageNormalizer> normalizer_;
    std::shared_ptr<IForwardTargetProvider> targetProvider_;
    std::shared_ptr<IBroadcaster> broadcaster_;

    std::mutex mutex_;
    std::uint64_t lastReceiveUs_ = 0;
};

} // namespace sc::forward
