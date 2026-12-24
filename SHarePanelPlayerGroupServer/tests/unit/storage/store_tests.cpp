#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>
#include <vector>

#include "syncplayer/storage/MemoryRoomStateStore.h"
#include "syncplayer/storage/StateCodec.h"

using namespace syncplayer::protocol;
using namespace syncplayer::room;
using namespace syncplayer::storage;

namespace {

int g_failures = 0;

void check(bool condition, const char* expression, int line)
{
    if (!condition) {
        std::printf("FAIL line %d: %s\n", line, expression);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void checkStoreStatus(StoreStatus actual, StoreStatus expected, int line)
{
    if (actual != expected) {
        std::printf("FAIL line %d: expected store status %s, got %s\n",
                    line,
                    storeStatusName(expected),
                    storeStatusName(actual));
        ++g_failures;
    }
}

#define CHECK_STORE(actual, expected) checkStoreStatus((actual), (expected), __LINE__)

RoomState sampleState()
{
    RoomState state;
    state.roomId = 42;
    state.epoch = 3;
    state.controlRev = 7;
    state.playbackId = 9;
    state.phase = Phase::Playing;
    state.materialId = "material-1";
    state.materialHash = std::string(64, 'a');
    state.lightingHash = std::string(64, 'c');
    state.lightingId = "lg-0001";
    state.lightingSizeBytes = 987654;
    state.playlistRevision = 2;
    state.startPositionUs = 100;
    state.startAtHostMonoUs = 200;
    state.positionUs = 300;
    state.playing = true;
    state.muted = true;
    state.volume = 55;
    state.expectedMask = 0x85;
    state.readyMask = 0x85;
    state.stoppedMask = 0x01;
    state.maxHostSeq = 12;
    return state;
}

std::deque<DedupEntry> sampleDedup()
{
    DedupEntry entry;
    entry.operationId = 1000;
    entry.hostSeq = 12;
    entry.epoch = 3;
    entry.playbackId = 9;
    entry.command = CommandType::Pause;
    entry.value = 0;
    entry.result = CommitResult::Committed;
    entry.controlRev = 7;
    return {entry};
}

void codecRoundTrip()
{
    const RoomState state = sampleState();
    const std::deque<DedupEntry> dedup = sampleDedup();

    std::vector<std::uint8_t> payload;
    CHECK(encodeRoomState(state, dedup, payload));
    CHECK(!payload.empty());

    RoomState decodedState;
    std::deque<DedupEntry> decodedDedup;
    std::string detail;
    CHECK(decodeRoomState(payload, decodedState, decodedDedup, detail));
    CHECK(decodedState == state);
    CHECK(decodedDedup == dedup);
}

void codecRejectsCorruption()
{
    std::vector<std::uint8_t> payload;
    CHECK(encodeRoomState(sampleState(), sampleDedup(), payload));

    RoomState state;
    std::deque<DedupEntry> dedup;
    std::string detail;

    std::vector<std::uint8_t> truncated = payload;
    truncated.pop_back();
    CHECK(!decodeRoomState(truncated, state, dedup, detail));

    std::vector<std::uint8_t> badMagic = payload;
    badMagic[0] = static_cast<std::uint8_t>(badMagic[0] ^ 0xFF);
    CHECK(!decodeRoomState(badMagic, state, dedup, detail));

    std::vector<std::uint8_t> trailing = payload;
    trailing.push_back(0);
    CHECK(!decodeRoomState(trailing, state, dedup, detail));

    CHECK(!decodeRoomState({}, state, dedup, detail));
}

void memoryStoreCasAndFencing()
{
    MemoryRoomStateStore store;
    CHECK_STORE(store.load(5).status, StoreStatus::NotFound);

    RoomCasRequest create;
    create.roomId = 5;
    create.expectedRevision = 0;
    create.epoch = 2;
    create.payload = {1, 2, 3};
    StoreResult created = store.compareAndSwap(create);
    CHECK_STORE(created.status, StoreStatus::Ok);
    CHECK(created.revision == 1);

    StoreLoadResult loaded = store.load(5);
    CHECK_STORE(loaded.status, StoreStatus::Ok);
    CHECK(loaded.revision == 1);
    CHECK(loaded.payload == create.payload);

    RoomCasRequest duplicate = create;
    duplicate.payload = {9};
    CHECK_STORE(store.compareAndSwap(duplicate).status, StoreStatus::Conflict);

    RoomCasRequest update;
    update.roomId = 5;
    update.expectedRevision = 1;
    update.epoch = 2;
    update.payload = {4, 5, 6};
    StoreResult updated = store.compareAndSwap(update);
    CHECK_STORE(updated.status, StoreStatus::Ok);
    CHECK(updated.revision == 2);

    RoomCasRequest staleEpoch;
    staleEpoch.roomId = 5;
    staleEpoch.expectedRevision = 2;
    staleEpoch.epoch = 1;
    staleEpoch.payload = {7};
    CHECK_STORE(store.compareAndSwap(staleEpoch).status, StoreStatus::NotLeader);

    store.failNextCas(StoreStatus::Unavailable);
    RoomCasRequest unavailable;
    unavailable.roomId = 5;
    unavailable.expectedRevision = 2;
    unavailable.epoch = 2;
    unavailable.payload = {8};
    CHECK_STORE(store.compareAndSwap(unavailable).status, StoreStatus::Unavailable);
    CHECK(store.load(5).revision == 2);
}

} // namespace

int main()
{
    codecRoundTrip();
    codecRejectsCorruption();
    memoryStoreCasAndFencing();

    if (g_failures == 0) {
        std::printf("storage tests passed\n");
        return 0;
    }
    std::printf("storage tests failed: %d\n", g_failures);
    return 1;
}
