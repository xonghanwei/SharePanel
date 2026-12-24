#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "syncplayer/room/RoomActor.h"
#include "syncplayer/storage/SqliteRoomStateStore.h"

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

void checkStatus(RoomStatus status, RoomError expected, int line)
{
    if (status.code != expected) {
        std::printf("FAIL line %d: expected room error %d, got %d (%s)\n",
                    line,
                    static_cast<int>(expected),
                    static_cast<int>(status.code),
                    status.detail.c_str());
        ++g_failures;
    }
}

#define CHECK_STATUS(status, expected) checkStatus((status), (expected), __LINE__)

void checkOutcome(const HostCommandOutcome& outcome,
                  CommitResult expectedResult,
                  RoomError expectedError,
                  int line)
{
    if (outcome.result != expectedResult || outcome.error != expectedError) {
        std::printf("FAIL line %d: expected result %d error %d, got result %d error %d\n",
                    line,
                    static_cast<int>(expectedResult),
                    static_cast<int>(expectedError),
                    static_cast<int>(outcome.result),
                    static_cast<int>(outcome.error));
        ++g_failures;
    }
}

#define CHECK_OUTCOME(outcome, result, error) \
    checkOutcome((outcome), (result), (error), __LINE__)

const std::string kHash(64, 'a');
constexpr RoomId kRoom = 9;

std::string tempDbPath()
{
    static int counter = 0;
    std::error_code error;
    std::filesystem::path directory = std::filesystem::temp_directory_path(error);
    if (error) {
        directory = std::filesystem::current_path(error);
    }
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    return (directory / ("sp_state_" + std::to_string(stamp) + "_" +
                         std::to_string(++counter) + ".db"))
        .string();
}

void cleanupDatabase(const std::string& path)
{
    std::error_code error;
    std::filesystem::remove(path, error);
    std::filesystem::remove(path + "-wal", error);
    std::filesystem::remove(path + "-shm", error);
}

Prepare makePrepare(Epoch epoch, PlaybackId playbackId, std::uint8_t expectedMask)
{
    Prepare prepare;
    prepare.epoch = epoch;
    prepare.playbackId = playbackId;
    prepare.materialId = "material-1";
    prepare.materialHash = kHash;
    prepare.playlistRevision = 1;
    prepare.startPositionUs = 0;
    prepare.expectedMask = expectedMask;
    return prepare;
}

Scheduled makeScheduled(Epoch epoch, PlaybackId playbackId)
{
    Scheduled message;
    message.epoch = epoch;
    message.playbackId = playbackId;
    message.startAtHostMonoUs = 1000;
    message.startPositionUs = 0;
    return message;
}

HostCommand makeCommand(Epoch epoch,
                        PlaybackId playbackId,
                        OperationId operationId,
                        HostSeq hostSeq,
                        CommandType command)
{
    HostCommand message;
    message.auth = AuthBlock{kRoom, Role::Host, 0, 0x5678};
    message.epoch = epoch;
    message.playbackId = playbackId;
    message.operationId = operationId;
    message.hostSeq = hostSeq;
    message.command = command;
    return message;
}

class NullPublisher : public IRoomPublisher {
public:
    void publishCommitted(const RoomState&) override {}
    void publishEvent(const RoomEvent&) override {}
    void publishControl(const ControlEvent&) override {}
};

void sqliteCasAndReopen()
{
    const std::string path = tempDbPath();
    {
        SqliteRoomStateStore store(path);
        CHECK_STORE(store.open().status, StoreStatus::Ok);
        CHECK_STORE(store.load(1).status, StoreStatus::NotFound);

        RoomCasRequest create;
        create.roomId = 1;
        create.expectedRevision = 0;
        create.epoch = 2;
        create.payload = {1, 2, 3};
        StoreResult created = store.compareAndSwap(create);
        CHECK_STORE(created.status, StoreStatus::Ok);
        CHECK(created.revision == 1);

        StoreLoadResult loaded = store.load(1);
        CHECK_STORE(loaded.status, StoreStatus::Ok);
        CHECK(loaded.revision == 1);
        CHECK(loaded.payload == create.payload);

        RoomCasRequest duplicate = create;
        duplicate.payload = {9};
        CHECK_STORE(store.compareAndSwap(duplicate).status, StoreStatus::Conflict);

        RoomCasRequest update;
        update.roomId = 1;
        update.expectedRevision = 1;
        update.epoch = 2;
        update.payload = {4, 5, 6};
        StoreResult updated = store.compareAndSwap(update);
        CHECK_STORE(updated.status, StoreStatus::Ok);
        CHECK(updated.revision == 2);

        RoomCasRequest staleEpoch;
        staleEpoch.roomId = 1;
        staleEpoch.expectedRevision = 2;
        staleEpoch.epoch = 1;
        staleEpoch.payload = {7};
        CHECK_STORE(store.compareAndSwap(staleEpoch).status, StoreStatus::NotLeader);

        store.close();
    }
    {
        SqliteRoomStateStore reopened(path);
        CHECK_STORE(reopened.open().status, StoreStatus::Ok);
        StoreLoadResult loaded = reopened.load(1);
        CHECK_STORE(loaded.status, StoreStatus::Ok);
        CHECK(loaded.revision == 2);
        CHECK(loaded.payload == std::vector<std::uint8_t>({4, 5, 6}));
    }
    cleanupDatabase(path);
}

void sqliteActorRestart()
{
    const std::string path = tempDbPath();
    {
        SqliteRoomStateStore store(path);
        CHECK_STORE(store.open().status, StoreStatus::Ok);
        NullPublisher publisher;
        RoomActor actor(kRoom, store, publisher);

        CHECK_STATUS(actor.load(), RoomError::Ok);
        CHECK_STATUS(actor.becomeLeader(1), RoomError::Ok);
        CHECK_STATUS(actor.prepare(makePrepare(1, 1, 0)), RoomError::Ok);
        CHECK_STATUS(actor.scheduled(makeScheduled(1, 1)), RoomError::Ok);
        CHECK_OUTCOME(actor.hostCommand(makeCommand(1, 1, 100, 1, CommandType::Play), 0),
                      CommitResult::Committed,
                      RoomError::Ok);
        CHECK(actor.state().phase == Phase::Playing);
    }
    {
        SqliteRoomStateStore store(path);
        CHECK_STORE(store.open().status, StoreStatus::Ok);
        NullPublisher publisher;
        RoomActor actor(kRoom, store, publisher);

        CHECK_STATUS(actor.load(), RoomError::Ok);
        CHECK(actor.state().phase == Phase::Playing);
        CHECK(actor.state().controlRev == 1);
        CHECK(actor.state().maxHostSeq == 1);
        CHECK_STATUS(actor.becomeLeader(2), RoomError::Ok);

        HostCommandOutcome duplicate =
            actor.hostCommand(makeCommand(1, 1, 100, 1, CommandType::Play), 0);
        CHECK_OUTCOME(duplicate, CommitResult::DuplicateCommitted, RoomError::Ok);
        CHECK(duplicate.controlRev == 1);

        CHECK_OUTCOME(actor.hostCommand(makeCommand(2, 1, 101, 2, CommandType::Pause), 0),
                      CommitResult::Committed,
                      RoomError::Ok);
        CHECK(actor.state().controlRev == 2);
    }
    cleanupDatabase(path);
}

} // namespace

int main()
{
    sqliteCasAndReopen();
    sqliteActorRestart();

    if (g_failures == 0) {
        std::printf("sqlite store tests passed\n");
        return 0;
    }
    std::printf("sqlite store tests failed: %d\n", g_failures);
    return 1;
}
