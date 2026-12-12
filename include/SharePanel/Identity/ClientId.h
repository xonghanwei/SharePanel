#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sc::identity {

using ClientGuid = std::array<std::uint8_t, 32>;

struct HardwareIdentity {
    std::vector<std::string> cpuIds;
    std::vector<std::string> gpuIds;
    std::uint64_t memoryBytes = 0;
    std::vector<std::string> memorySerials;
    std::vector<std::string> diskSerials;
    std::vector<std::string> boardIds;
};

enum class ClientIdError {
    Ok,
    CollectionFailed,
    InsufficientEntropy,
    UnsupportedPlatform,
    HashFailed,
    InvalidArgument,
    InternalError
};

inline const char* clientIdErrorName(ClientIdError error) {
    switch (error) {
    case ClientIdError::Ok: return "Ok";
    case ClientIdError::CollectionFailed: return "CollectionFailed";
    case ClientIdError::InsufficientEntropy: return "InsufficientEntropy";
    case ClientIdError::UnsupportedPlatform: return "UnsupportedPlatform";
    case ClientIdError::HashFailed: return "HashFailed";
    case ClientIdError::InvalidArgument: return "InvalidArgument";
    case ClientIdError::InternalError: return "InternalError";
    }
    return "Unknown";
}

struct ClientIdResult {
    ClientIdError error = ClientIdError::InternalError;
    ClientGuid value{};

    bool ok() const { return error == ClientIdError::Ok; }
};

class IHardwareInfoCollector {
public:
    virtual ~IHardwareInfoCollector() = default;
    virtual ClientIdError collect(HardwareIdentity& identity) const = 0;
};

class IClientIdGenerator {
public:
    virtual ~IClientIdGenerator() = default;
    virtual ClientIdError generate(const HardwareIdentity& identity,
                                   ClientGuid& guid) const = 0;
};

class IClientIdProvider {
public:
    virtual ~IClientIdProvider() = default;
    virtual ClientIdResult get() const = 0;
    virtual ClientIdError refresh() = 0;
    virtual HardwareIdentity lastIdentity() const = 0;
};

std::string guidToHex(const ClientGuid& guid);

std::uint32_t deriveProtocolClientId(const ClientGuid& guid);

class StableClientIdGenerator final : public IClientIdGenerator {
public:
    ClientIdError generate(const HardwareIdentity& identity,
                           ClientGuid& guid) const override;
};

class ClientIdProvider final : public IClientIdProvider {
public:
    ClientIdProvider(std::shared_ptr<IHardwareInfoCollector> collector,
                     std::shared_ptr<IClientIdGenerator> generator);

    ClientIdResult get() const override;
    ClientIdError refresh() override;
    HardwareIdentity lastIdentity() const override;

private:
    ClientIdResult refreshLocked() const;

    std::shared_ptr<IHardwareInfoCollector> collector_;
    std::shared_ptr<IClientIdGenerator> generator_;
    mutable std::mutex mutex_;
    mutable ClientIdResult cached_;
    mutable HardwareIdentity lastIdentity_;
};

#if defined(_WIN32)
class WindowsHardwareInfoCollector final : public IHardwareInfoCollector {
public:
    ClientIdError collect(HardwareIdentity& identity) const override;
};
#else
class PortableHardwareInfoCollector final : public IHardwareInfoCollector {
public:
    ClientIdError collect(HardwareIdentity& identity) const override;
};

// 兼容旧调用名；非 Windows 平台现由 Qt 采集器提供稳定信号。
using UnsupportedHardwareInfoCollector = PortableHardwareInfoCollector;
#endif

std::shared_ptr<IClientIdProvider> createDefaultClientIdProvider();

} // namespace sc::identity
