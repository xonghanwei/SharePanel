#include "SharePanel/Persistence/OutboxInbox.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <limits>
#include <utility>

namespace sc::persistence {
namespace {

namespace fs = std::filesystem;

constexpr std::uint32_t kOutboxMagic = 0x424F5053u;
constexpr std::uint32_t kInboxMagic  = 0x4E495053u;
constexpr std::uint8_t kFormatVersion = 1;

struct ProcessedMarker {
    std::string envelopeId;
    std::uint64_t timestampUs = 0;
};

void appendU32(Bytes& out, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu));
    }
}

void appendU64(Bytes& out, std::uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu));
    }
}

void appendString(Bytes& out, const std::string& value) {
    appendU32(out, static_cast<std::uint32_t>(value.size()));
    out.insert(out.end(), value.begin(), value.end());
}

bool readU32(const Bytes& in, std::size_t& pos, std::uint32_t& value) {
    if (pos > in.size() || in.size() - pos < 4) return false;
    value = 0;
    for (unsigned i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(in[pos + i]) << (i * 8);
    }
    pos += 4;
    return true;
}

bool readU64(const Bytes& in, std::size_t& pos, std::uint64_t& value) {
    if (pos > in.size() || in.size() - pos < 8) return false;
    value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(in[pos + i]) << (i * 8);
    }
    pos += 8;
    return true;
}

bool readString(const Bytes& in, std::size_t& pos, std::string& value) {
    std::uint32_t length = 0;
    if (!readU32(in, pos, length)) return false;
    if (length > in.size() - pos) return false;
    value.assign(reinterpret_cast<const char*>(in.data() + pos), length);
    pos += length;
    return true;
}

Bytes serializeRecord(const SyncRecord& record) {
    Bytes out;
    appendU32(out, kOutboxMagic);
    out.push_back(kFormatVersion);
    appendString(out, record.envelopeId);
    appendString(out, record.streamKey);
    appendU32(out, static_cast<std::uint32_t>(record.payload.size()));
    out.insert(out.end(), record.payload.begin(), record.payload.end());
    appendU32(out, record.attempts);
    appendU64(out, record.createdUs);
    appendU64(out, record.lastAttemptUs);
    appendU64(out, record.flags);
    return out;
}

bool deserializeRecord(const Bytes& data, SyncRecord& record) {
    std::size_t pos = 0;
    std::uint32_t magic = 0;
    if (!readU32(data, pos, magic) || magic != kOutboxMagic) return false;
    if (pos >= data.size() || data[pos] != kFormatVersion) return false;
    ++pos;

    SyncRecord parsed;
    if (!readString(data, pos, parsed.envelopeId)) return false;
    if (!readString(data, pos, parsed.streamKey)) return false;
    std::uint32_t payloadLength = 0;
    if (!readU32(data, pos, payloadLength)) return false;
    if (payloadLength > data.size() - pos) return false;
    const auto from = static_cast<std::ptrdiff_t>(pos);
    const auto to = static_cast<std::ptrdiff_t>(pos + payloadLength);
    parsed.payload.assign(data.begin() + from, data.begin() + to);
    pos += payloadLength;
    if (!readU32(data, pos, parsed.attempts)) return false;
    if (!readU64(data, pos, parsed.createdUs)) return false;
    if (!readU64(data, pos, parsed.lastAttemptUs)) return false;
    if (!readU64(data, pos, parsed.flags)) return false;
    if (pos != data.size()) return false;
    record = std::move(parsed);
    return true;
}

Bytes serializeProcessed(const std::string& envelopeId, std::uint64_t nowUs) {
    Bytes out;
    appendU32(out, kInboxMagic);
    out.push_back(kFormatVersion);
    appendU64(out, nowUs);
    appendString(out, envelopeId);
    return out;
}

bool deserializeProcessed(const Bytes& data, ProcessedMarker& marker) {
    std::size_t pos = 0;
    std::uint32_t magic = 0;
    if (!readU32(data, pos, magic) || magic != kInboxMagic) return false;
    if (pos >= data.size() || data[pos] != kFormatVersion) return false;
    ++pos;

    ProcessedMarker parsed;
    if (!readU64(data, pos, parsed.timestampUs)) return false;
    if (!readString(data, pos, parsed.envelopeId)) return false;
    if (pos != data.size()) return false;
    marker = std::move(parsed);
    return true;
}

std::uint64_t hashId(const std::string& id) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : id) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::string idFileName(const std::string& id) {
    char hex[17] = {0};
    std::snprintf(hex, sizeof(hex), "%016llx",
                  static_cast<unsigned long long>(hashId(id)));
    return std::string(hex) + ".rec";
}

bool isRecordFile(const fs::path& path) {
    return path.extension() == ".rec";
}

std::atomic<std::uint64_t> gWriteCounter{0};

PersistenceStatus atomicWrite(const fs::path& target, const Bytes& data) {
    try {
        fs::create_directories(target.parent_path());
        fs::path tmp = target;
        tmp += fs::path(".tmp." + std::to_string(
                   gWriteCounter.fetch_add(1, std::memory_order_relaxed)));
        {
            std::ofstream stream(tmp, std::ios::binary | std::ios::trunc);
            if (!stream.is_open()) return PersistenceStatus::IOError;
            if (!data.empty()) {
                stream.write(reinterpret_cast<const char*>(data.data()),
                             static_cast<std::streamsize>(data.size()));
            }
            stream.flush();
            if (!stream) {
                std::error_code ignored;
                fs::remove(tmp, ignored);
                return PersistenceStatus::IOError;
            }
        }
        std::error_code ec;
        if (fs::exists(target, ec)) {
            if (ec) {
                std::error_code ignoredRemove;
                fs::remove(tmp, ignoredRemove);
                return PersistenceStatus::IOError;
            }
            fs::remove(target, ec);
            if (ec) {
                std::error_code ignoredRemove;
                fs::remove(tmp, ignoredRemove);
                return PersistenceStatus::IOError;
            }
        }
        fs::rename(tmp, target, ec);
        if (ec) {
            std::error_code ignoredRemove;
            fs::remove(tmp, ignoredRemove);
            return PersistenceStatus::IOError;
        }
        return PersistenceStatus::Ok;
    } catch (...) {
        return PersistenceStatus::IOError;
    }
}

PersistenceStatus readBinaryFile(const fs::path& path, Bytes& out) {
    try {
        std::ifstream stream(path, std::ios::binary | std::ios::ate);
        if (!stream.is_open()) return PersistenceStatus::IOError;
        const std::streamoff size = stream.tellg();
        if (size < 0) return PersistenceStatus::IOError;
        out.assign(static_cast<std::size_t>(size), 0);
        stream.seekg(0, std::ios::beg);
        if (!out.empty()) {
            stream.read(reinterpret_cast<char*>(out.data()), size);
        }
        if (!stream) {
            out.clear();
            return PersistenceStatus::IOError;
        }
        return PersistenceStatus::Ok;
    } catch (...) {
        return PersistenceStatus::IOError;
    }
}

PersistenceStatus clearRecords(const fs::path& dir) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) {
        return ec ? PersistenceStatus::IOError : PersistenceStatus::Ok;
    }
    if (!fs::is_directory(dir, ec) || ec) return PersistenceStatus::IOError;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path path = it->path();
        if (!isRecordFile(path)) continue;
        const bool regular = fs::is_regular_file(path, ec);
        if (ec) return PersistenceStatus::IOError;
        if (!regular) continue;
        fs::remove(path, ec);
        if (ec) return PersistenceStatus::IOError;
    }
    return ec ? PersistenceStatus::IOError : PersistenceStatus::Ok;
}

} // namespace

FileOutboxInbox::FileOutboxInbox(fs::path directory)
    : directory_(std::move(directory)) {
    std::error_code ec;
    fs::create_directories(outboxDir(), ec);
    fs::create_directories(inboxDir(), ec);
}

fs::path FileOutboxInbox::outboxDir() const { return directory_ / "outbox"; }
fs::path FileOutboxInbox::inboxDir() const { return directory_ / "inbox"; }

PersistenceStatus FileOutboxInbox::enqueue(const SyncRecord& record) {
    if (record.envelopeId.empty()) return PersistenceStatus::InvalidRecord;
    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path path = outboxDir() / idFileName(record.envelopeId);
    std::error_code ec;
    if (fs::exists(path, ec)) {
        if (ec) return PersistenceStatus::IOError;
        Bytes existing;
        const PersistenceStatus status = readBinaryFile(path, existing);
        if (status != PersistenceStatus::Ok) return status;
        SyncRecord old;
        if (!deserializeRecord(existing, old)) return PersistenceStatus::InvalidRecord;
        if (old.envelopeId == record.envelopeId) return PersistenceStatus::Duplicate;
        return PersistenceStatus::InvalidRecord;
    }
    return atomicWrite(path, serializeRecord(record));
}

PersistenceResult<std::vector<SyncRecord>> FileOutboxInbox::peek(std::size_t limit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    PersistenceResult<std::vector<SyncRecord>> result;
    std::error_code ec;
    if (!fs::is_directory(outboxDir(), ec)) {
        result.status = PersistenceStatus::IOError;
        return result;
    }
    for (fs::directory_iterator it(outboxDir(), ec), end; !ec && it != end;
         it.increment(ec)) {
        const fs::path path = it->path();
        if (!isRecordFile(path)) continue;
        const bool regular = fs::is_regular_file(path, ec);
        if (ec) {
            result.status = PersistenceStatus::IOError;
            return result;
        }
        if (!regular) continue;
        Bytes data;
        const PersistenceStatus status = readBinaryFile(path, data);
        if (status != PersistenceStatus::Ok) {
            result.status = status;
            return result;
        }
        SyncRecord record;
        if (!deserializeRecord(data, record)) {
            result.status = PersistenceStatus::InvalidRecord;
            return result;
        }
        result.value.push_back(std::move(record));
    }
    if (ec) {
        result.status = PersistenceStatus::IOError;
        result.value.clear();
        return result;
    }
    std::sort(result.value.begin(), result.value.end(),
              [](const SyncRecord& a, const SyncRecord& b) {
                  if (a.createdUs != b.createdUs) return a.createdUs < b.createdUs;
                  return a.envelopeId < b.envelopeId;
              });
    if (limit > 0 && result.value.size() > limit) result.value.resize(limit);
    result.status = PersistenceStatus::Ok;
    return result;
}

PersistenceStatus FileOutboxInbox::markAttempted(const std::string& envelopeId,
                                                 std::uint64_t nowUs) {
    if (envelopeId.empty()) return PersistenceStatus::InvalidRecord;
    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path path = outboxDir() / idFileName(envelopeId);
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        return ec ? PersistenceStatus::IOError : PersistenceStatus::NotFound;
    }
    Bytes data;
    const PersistenceStatus status = readBinaryFile(path, data);
    if (status != PersistenceStatus::Ok) return status;
    SyncRecord record;
    if (!deserializeRecord(data, record) || record.envelopeId != envelopeId) {
        return PersistenceStatus::InvalidRecord;
    }
    if (record.attempts < std::numeric_limits<std::uint32_t>::max()) ++record.attempts;
    record.lastAttemptUs = nowUs;
    return atomicWrite(path, serializeRecord(record));
}

PersistenceStatus FileOutboxInbox::remove(const std::string& envelopeId) {
    if (envelopeId.empty()) return PersistenceStatus::InvalidRecord;
    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path path = outboxDir() / idFileName(envelopeId);
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        return ec ? PersistenceStatus::IOError : PersistenceStatus::NotFound;
    }
    fs::remove(path, ec);
    return ec ? PersistenceStatus::IOError : PersistenceStatus::Ok;
}

PersistenceStatus FileOutboxInbox::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    return clearRecords(outboxDir());
}

PersistenceStatus FileOutboxInbox::rememberProcessed(const std::string& envelopeId,
                                                     std::uint64_t nowUs) {
    if (envelopeId.empty()) return PersistenceStatus::InvalidRecord;
    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path path = inboxDir() / idFileName(envelopeId);
    std::error_code ec;
    if (fs::exists(path, ec)) {
        if (ec) return PersistenceStatus::IOError;
        Bytes data;
        const PersistenceStatus status = readBinaryFile(path, data);
        if (status != PersistenceStatus::Ok) return status;
        ProcessedMarker marker;
        if (!deserializeProcessed(data, marker)) return PersistenceStatus::InvalidRecord;
        if (marker.envelopeId == envelopeId) return PersistenceStatus::Duplicate;
        return PersistenceStatus::InvalidRecord;
    }
    return atomicWrite(path, serializeProcessed(envelopeId, nowUs));
}

PersistenceResult<bool> FileOutboxInbox::hasProcessed(const std::string& envelopeId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    PersistenceResult<bool> result;
    result.status = PersistenceStatus::Ok;
    if (envelopeId.empty()) {
        result.status = PersistenceStatus::InvalidRecord;
        return result;
    }
    const fs::path path = inboxDir() / idFileName(envelopeId);
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        if (ec) result.status = PersistenceStatus::IOError;
        return result;
    }
    Bytes data;
    const PersistenceStatus status = readBinaryFile(path, data);
    if (status != PersistenceStatus::Ok) {
        result.status = status;
        return result;
    }
    ProcessedMarker marker;
    if (!deserializeProcessed(data, marker) || marker.envelopeId != envelopeId) {
        result.status = PersistenceStatus::InvalidRecord;
        return result;
    }
    result.value = true;
    return result;
}

PersistenceStatus FileOutboxInbox::clearProcessed() {
    std::lock_guard<std::mutex> lock(mutex_);
    return clearRecords(inboxDir());
}

} // namespace sc::persistence
