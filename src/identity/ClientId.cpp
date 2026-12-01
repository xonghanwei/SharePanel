#include "SharePanel/Identity/ClientId.h"

#include <algorithm>
#include <cctype>

#include "Sha256.h"

namespace sc::identity {
namespace {

std::string normalizeValue(std::string value) {
    std::string out;
    out.reserve(value.size());
    bool pendingSpace = false;

    for (unsigned char ch : value) {
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == '|') {
            pendingSpace = !out.empty();
            continue;
        }
        if (std::isspace(ch)) {
            pendingSpace = !out.empty();
            continue;
        }
        if (pendingSpace) {
            out.push_back(' ');
            pendingSpace = false;
        }
        out.push_back(static_cast<char>(std::toupper(ch)));
    }

    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

std::string joinNormalized(const std::vector<std::string>& values) {
    std::vector<std::string> normalized;
    normalized.reserve(values.size());
    for (const auto& value : values) {
        const auto item = normalizeValue(value);
        if (!item.empty()) {
            normalized.push_back(item);
        }
    }

    std::sort(normalized.begin(), normalized.end());
    normalized.erase(std::unique(normalized.begin(), normalized.end()), normalized.end());

    std::string out;
    for (const auto& item : normalized) {
        if (!out.empty()) {
            out.push_back('|');
        }
        out += item;
    }
    return out;
}

void appendHashLine(std::string& canonical, const char* key,
                    const std::vector<std::string>& values) {
    canonical += key;
    canonical.push_back('=');
    canonical += detail::sha256Hex(joinNormalized(values));
    canonical.push_back('\n');
}

std::size_t stableSignalCount(const HardwareIdentity& identity) {
    std::size_t count = 0;
    count += joinNormalized(identity.cpuIds).empty() ? 0 : 1;
    count += joinNormalized(identity.gpuIds).empty() ? 0 : 1;
    count += (identity.memoryBytes > 0 || !joinNormalized(identity.memorySerials).empty()) ? 1 : 0;
    count += joinNormalized(identity.diskSerials).empty() ? 0 : 1;
    count += joinNormalized(identity.boardIds).empty() ? 0 : 1;
    return count;
}

} // namespace

std::string guidToHex(const ClientGuid& guid) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (std::uint8_t byte : guid) {
        out.push_back(kHex[(byte >> 4) & 0x0Fu]);
        out.push_back(kHex[byte & 0x0Fu]);
    }
    return out;
}

std::uint32_t deriveProtocolClientId(const ClientGuid& guid) {
    std::uint32_t hash = 2166136261u;
    for (std::uint8_t byte : guid) {
        hash ^= byte;
        hash *= 16777619u;
    }
    return hash == 0 ? 1u : hash;
}

ClientIdError StableClientIdGenerator::generate(const HardwareIdentity& identity,
                                                ClientGuid& guid) const {
    if (stableSignalCount(identity) < 2) {
        return ClientIdError::InsufficientEntropy;
    }

    std::string canonical = "SC-CLIENT-ID-V1\n";
    appendHashLine(canonical, "CPU", identity.cpuIds);
    appendHashLine(canonical, "GPU", identity.gpuIds);
    appendHashLine(canonical, "MEM", {std::to_string(identity.memoryBytes)});
    appendHashLine(canonical, "MSERIAL", identity.memorySerials);
    appendHashLine(canonical, "DISK", identity.diskSerials);
    appendHashLine(canonical, "BOARD", identity.boardIds);

    guid = detail::sha256(canonical);
    return ClientIdError::Ok;
}

ClientIdProvider::ClientIdProvider(
    std::shared_ptr<IHardwareInfoCollector> collector,
    std::shared_ptr<IClientIdGenerator> generator)
    : collector_(std::move(collector)),
      generator_(std::move(generator)) {}

ClientIdResult ClientIdProvider::get() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!cached_.ok()) {
        return refreshLocked();
    }
    return cached_;
}

ClientIdError ClientIdProvider::refresh() {
    std::lock_guard<std::mutex> lock(mutex_);
    return refreshLocked().error;
}

HardwareIdentity ClientIdProvider::lastIdentity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastIdentity_;
}

ClientIdResult ClientIdProvider::refreshLocked() const {
    cached_ = ClientIdResult{};
    if (!collector_ || !generator_) {
        cached_.error = ClientIdError::InvalidArgument;
        return cached_;
    }

    HardwareIdentity identity;
    const auto collectError = collector_->collect(identity);
    if (collectError != ClientIdError::Ok) {
        cached_.error = collectError;
        return cached_;
    }

    ClientGuid guid{};
    const auto generateError = generator_->generate(identity, guid);
    if (generateError != ClientIdError::Ok) {
        cached_.error = generateError;
        return cached_;
    }

    lastIdentity_ = identity;
    cached_.error = ClientIdError::Ok;
    cached_.value = guid;
    return cached_;
}

#if !defined(_WIN32)
ClientIdError UnsupportedHardwareInfoCollector::collect(HardwareIdentity&) const {
    return ClientIdError::UnsupportedPlatform;
}
#endif

std::shared_ptr<IClientIdProvider> createDefaultClientIdProvider() {
#if defined(_WIN32)
    auto collector = std::make_shared<WindowsHardwareInfoCollector>();
#else
    auto collector = std::make_shared<UnsupportedHardwareInfoCollector>();
#endif
    return std::make_shared<ClientIdProvider>(
        collector, std::make_shared<StableClientIdGenerator>());
}

} // namespace sc::identity
