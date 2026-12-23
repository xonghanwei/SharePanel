#include "client_id_tests.h"

#include <algorithm>
#include <cassert>
#include <iostream>
#include <memory>

#include "Sha256.h"
#include "SharePanel/Identity/ClientId.h"

namespace sc::tests {
namespace {

using namespace sc::identity;

class FakeHardwareCollector final : public IHardwareInfoCollector {
public:
    explicit FakeHardwareCollector(HardwareIdentity identity)
        : identity_(std::move(identity)) {}

    ClientIdError collect(HardwareIdentity& identity) const override {
        ++calls;
        if (error != ClientIdError::Ok) {
            return error;
        }
        identity = identity_;
        return ClientIdError::Ok;
    }

    mutable int calls = 0;
    mutable ClientIdError error = ClientIdError::Ok;

private:
    HardwareIdentity identity_;
};

HardwareIdentity sampleIdentity() {
    HardwareIdentity identity;
    identity.cpuIds = {"Intel(R) Core(TM) i7-9700K CPU @ 3.60GHz", "CPU-ID-1234"};
    identity.gpuIds = {"NVIDIA GeForce RTX 3070", "PCI\\VEN_10DE&DEV_2484"};
    identity.memoryBytes = 34359738368ull;
    identity.memorySerials = {"MEM-A1", "MEM-B2"};
    identity.diskSerials = {"DISK-SERIAL-0001"};
    identity.boardIds = {"BOARD-UUID-9F8E7D6C"};
    return identity;
}

void testSha256() {
    const auto emptyHash = detail::sha256Hex("");
    assert(emptyHash ==
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    const auto abcHash = detail::sha256Hex("abc");
    assert(abcHash ==
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

void testGeneratorStability() {
    StableClientIdGenerator generator;
    const auto identity = sampleIdentity();

    ClientGuid first{};
    ClientGuid second{};
    assert(generator.generate(identity, first) == ClientIdError::Ok);
    assert(generator.generate(identity, second) == ClientIdError::Ok);
    assert(first == second);

    const auto hex = guidToHex(first);
    assert(hex.size() == 64);
    assert(hex.find_first_not_of("0123456789abcdef") == std::string::npos);

    auto reordered = identity;
    std::reverse(reordered.gpuIds.begin(), reordered.gpuIds.end());
    std::reverse(reordered.diskSerials.begin(), reordered.diskSerials.end());
    reordered.cpuIds.push_back("  intel(r) core(tm) i7-9700k cpu @ 3.60ghz  ");

    ClientGuid normalized{};
    assert(generator.generate(reordered, normalized) == ClientIdError::Ok);
    assert(normalized == first);

    auto changed = identity;
    changed.diskSerials = {"DISK-SERIAL-9999"};
    ClientGuid changedGuid{};
    assert(generator.generate(changed, changedGuid) == ClientIdError::Ok);
    assert(changedGuid != first);

    assert(deriveProtocolClientId(first) == deriveProtocolClientId(first));
    assert(deriveProtocolClientId(first) != 0);
    assert(deriveProtocolClientId(first) != deriveProtocolClientId(changedGuid));
}

void testInsufficientEntropy() {
    StableClientIdGenerator generator;
    HardwareIdentity identity;
    identity.cpuIds = {"CPU-ONLY"};

    ClientGuid guid{};
    assert(generator.generate(identity, guid) == ClientIdError::InsufficientEntropy);
}

void testProviderCaching() {
    auto collector = std::make_shared<FakeHardwareCollector>(sampleIdentity());
    auto provider = std::make_shared<ClientIdProvider>(
        collector, std::make_shared<StableClientIdGenerator>());

    const auto first = provider->get();
    const auto second = provider->get();
    assert(first.ok());
    assert(first.value == second.value);
    assert(collector->calls == 1);

    assert(provider->refresh() == ClientIdError::Ok);
    assert(collector->calls == 2);
    assert(provider->get().value == first.value);
    assert(provider->lastIdentity().cpuIds.size() == 2);

    collector->error = ClientIdError::CollectionFailed;
    assert(provider->refresh() == ClientIdError::CollectionFailed);
    assert(provider->get().error == ClientIdError::CollectionFailed);

    collector->error = ClientIdError::Ok;
    assert(provider->refresh() == ClientIdError::Ok);
    assert(provider->get().value == first.value);
}

} // namespace

void runClientIdTests() {
    testSha256();
    testGeneratorStability();
    testInsufficientEntropy();
    testProviderCaching();

    std::cout << "ClientId tests passed" << std::endl;
}

} // namespace sc::tests
