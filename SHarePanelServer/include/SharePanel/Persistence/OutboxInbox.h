#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "SharePanel/Core/Types.h"

namespace sc::persistence {

struct SyncRecord {
    std::string envelopeId;
    std::string streamKey;
    Bytes payload;
    std::uint32_t attempts = 0;
    std::uint64_t createdUs = 0;
    std::uint64_t lastAttemptUs = 0;
    std::uint64_t flags = 0;
};

enum class PersistenceStatus { Ok, NotFound, IOError, InvalidRecord, Duplicate };

inline const char* persistenceStatusName(PersistenceStatus status) {
    switch (status) {
    case PersistenceStatus::Ok: return "Ok";
    case PersistenceStatus::NotFound: return "NotFound";
    case PersistenceStatus::IOError: return "IOError";
    case PersistenceStatus::InvalidRecord: return "InvalidRecord";
    case PersistenceStatus::Duplicate: return "Duplicate";
    }
    return "Unknown";
}

template <typename T>
struct PersistenceResult {
    PersistenceStatus status = PersistenceStatus::IOError;
    T value{};
    bool ok() const { return status == PersistenceStatus::Ok; }
};

class IOutbox {
public:
    virtual ~IOutbox() = default;
    virtual PersistenceStatus enqueue(const SyncRecord& record) = 0;
    virtual PersistenceResult<std::vector<SyncRecord>> peek(std::size_t limit) const = 0;
    virtual PersistenceStatus markAttempted(const std::string& envelopeId,
                                            std::uint64_t nowUs) = 0;
    virtual PersistenceStatus remove(const std::string& envelopeId) = 0;
    virtual PersistenceStatus clear() = 0;
};

class IInbox {
public:
    virtual ~IInbox() = default;
    virtual PersistenceStatus rememberProcessed(const std::string& envelopeId,
                                                std::uint64_t nowUs) = 0;
    virtual PersistenceResult<bool> hasProcessed(const std::string& envelopeId) const = 0;
    virtual PersistenceStatus clearProcessed() = 0;
};

class FileOutboxInbox final : public IOutbox, public IInbox {
public:
    explicit FileOutboxInbox(std::filesystem::path directory);

    PersistenceStatus enqueue(const SyncRecord& record) override;
    PersistenceResult<std::vector<SyncRecord>> peek(std::size_t limit) const override;
    PersistenceStatus markAttempted(const std::string& envelopeId,
                                    std::uint64_t nowUs) override;
    PersistenceStatus remove(const std::string& envelopeId) override;
    PersistenceStatus clear() override;

    PersistenceStatus rememberProcessed(const std::string& envelopeId,
                                        std::uint64_t nowUs) override;
    PersistenceResult<bool> hasProcessed(const std::string& envelopeId) const override;
    PersistenceStatus clearProcessed() override;

    const std::filesystem::path& directory() const { return directory_; }

private:
    std::filesystem::path outboxDir() const;
    std::filesystem::path inboxDir() const;

    std::filesystem::path directory_;
    mutable std::mutex mutex_;
};

} // namespace sc::persistence

namespace sc {
using SyncRecord = persistence::SyncRecord;
using PersistenceStatus = persistence::PersistenceStatus;
template <typename T>
using PersistenceResult = persistence::PersistenceResult<T>;
using IOutbox = persistence::IOutbox;
using IInbox = persistence::IInbox;
using FileOutboxInbox = persistence::FileOutboxInbox;
using persistence::persistenceStatusName;
} // namespace sc
