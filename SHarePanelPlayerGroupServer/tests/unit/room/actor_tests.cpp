#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "syncplayer/room/RoomActor.h"
#include "syncplayer/storage/MemoryRoomStateStore.h"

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
constexpr RoomId kRoom = 7;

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

Ready makeReady(Epoch epoch, PlaybackId playbackId, SessionId sessionId)
{
    Ready message;
    message.auth = AuthBlock{kRoom, Role::Replica, sessionId, 0x1234};
    message.epoch = epoch;
    message.playbackId = playbackId;
    message.materialHash = kHash;
    message.ready = true;
    return message;
}

Stopped makeStopped(Epoch epoch, PlaybackId playbackId, SessionId sessionId)
{
    Stopped message;
    message.auth = AuthBlock{kRoom, Role::Replica, sessionId, 0x1234};
    message.epoch = epoch;
    message.playbackId = playbackId;
    message.reason = StopReason::Normal;
    return message;
}

Scheduled makeScheduled(Epoch epoch, PlaybackId playbackId, MonoUs startAtHostMonoUs = 1000)
{
    Scheduled message;
    message.epoch = epoch;
    message.playbackId = playbackId;
    message.startAtHostMonoUs = startAtHostMonoUs;
    message.startPositionUs = 0;
    return message;
}

HostCommand makeCommand(Epoch epoch,
                        PlaybackId playbackId,
                        OperationId operationId,
                        HostSeq hostSeq,
                        CommandType command,
                        std::uint64_t value = 0)
{
    HostCommand message;
    message.auth = AuthBlock{kRoom, Role::Host, 0, 0x5678};
    message.epoch = epoch;
    message.playbackId = playbackId;
    message.operationId = operationId;
    message.hostSeq = hostSeq;
    message.command = command;
    message.value = value;
    return message;
}

struct Journal {
    std::vector<std::string> entries;
};

bool hasEntry(const Journal& journal, const char* entry)
{
    for (const std::string& item : journal.entries) {
        if (item == entry) {
            return true;
        }
    }
    return false;
}

class JournalStore : public MemoryRoomStateStore {
public:
    explicit JournalStore(Journal& journal)
        : journal_(journal)
    {
    }

    StoreResult compareAndSwap(const RoomCasRequest& request) override
    {
        journal_.entries.push_back("cas");
        return MemoryRoomStateStore::compareAndSwap(request);
    }

private:
    Journal& journal_;
};

class RecordingPublisher : public IRoomPublisher {
public:
    explicit RecordingPublisher(Journal& journal)
        : journal_(journal)
    {
    }

    void publishCommitted(const RoomState& state) override
    {
        journal_.entries.push_back("committed");
        states.push_back(state);
    }

    void publishEvent(const RoomEvent& event) override
    {
        journal_.entries.push_back("event");
        events.push_back(event);
    }

    void publishControl(const ControlEvent& event) override
    {
        journal_.entries.push_back("control");
        controls.push_back(event);
    }

    std::vector<RoomState> states;
    std::vector<RoomEvent> events;
    std::vector<ControlEvent> controls;

private:
    Journal& journal_;
};

struct Fixture {
    Journal journal;
    JournalStore store{journal};
    RecordingPublisher publisher{journal};
    RoomActor actor{kRoom, store, publisher};

    RoomStatus init()
    {
        RoomStatus status = actor.load();
        if (!status.ok()) {
            return status;
        }
        return actor.becomeLeader(1);
    }

    void clearJournal() { journal.entries.clear(); }
};

void freshLeader()
{
    Fixture fixture;
    CHECK_STATUS(fixture.actor.load(), RoomError::Ok);
    CHECK(fixture.actor.revision() == 0);
    CHECK_STATUS(fixture.actor.becomeLeader(1), RoomError::Ok);
    CHECK(fixture.actor.isLeader());
    CHECK(fixture.actor.epoch() == 1);
    CHECK(fixture.actor.revision() == 1);
    CHECK(fixture.actor.state().phase == Phase::Idle);
}

void commitBeforePublish()
{
    Fixture fixture;
    CHECK_STATUS(fixture.init(), RoomError::Ok);
    fixture.clearJournal();

    CHECK_STATUS(fixture.actor.prepare(makePrepare(1, 1, 0)), RoomError::Ok);
    CHECK(fixture.journal.entries ==
          std::vector<std::string>({"cas", "committed", "event"}));
    CHECK(fixture.publisher.events.size() == 1);
    CHECK(fixture.publisher.events[0].type == RoomEventType::AllReady);

    fixture.clearJournal();
    CHECK_STATUS(fixture.actor.scheduled(makeScheduled(1, 1)), RoomError::Ok);
    CHECK(fixture.journal.entries == std::vector<std::string>({"cas", "committed"}));

    fixture.clearJournal();
    const HostCommand play = makeCommand(1, 1, 100, 1, CommandType::Play);
    CHECK_OUTCOME(fixture.actor.hostCommand(play, 0), CommitResult::Committed, RoomError::Ok);
    CHECK(fixture.journal.entries ==
          std::vector<std::string>({"cas", "committed", "control"}));
    CHECK(fixture.actor.state().controlRev == 1);
    CHECK(fixture.publisher.controls.size() == 1);
    CHECK(fixture.publisher.controls[0].controlRev == 1);
    CHECK(fixture.publisher.controls[0].operationId == 100);
}

void casConflictRollsBack()
{
    Fixture fixture;
    CHECK_STATUS(fixture.init(), RoomError::Ok);
    CHECK_STATUS(fixture.actor.prepare(makePrepare(1, 1, 0x01)), RoomError::Ok);
    fixture.clearJournal();

    fixture.store.failNextCas(StoreStatus::Conflict);
    CHECK_STATUS(fixture.actor.ready(makeReady(1, 1, 0)), RoomError::StorageConflict);

    CHECK(!fixture.actor.isLeader());
    CHECK(fixture.actor.state().readyMask == 0);
    CHECK(!hasEntry(fixture.journal, "committed"));
    CHECK(!hasEntry(fixture.journal, "event"));

    fixture.clearJournal();
    CHECK_STATUS(fixture.actor.prepare(makePrepare(1, 2, 0)), RoomError::NotLeader);
    CHECK(fixture.journal.entries.empty());
}

void storageTimeoutRetriesSafely()
{
    Fixture fixture;
    CHECK_STATUS(fixture.init(), RoomError::Ok);
    CHECK_STATUS(fixture.actor.prepare(makePrepare(1, 1, 0)), RoomError::Ok);
    CHECK_STATUS(fixture.actor.scheduled(makeScheduled(1, 1)), RoomError::Ok);
    fixture.clearJournal();

    const HostCommand play = makeCommand(1, 1, 10, 1, CommandType::Play);
    fixture.store.failNextCas(StoreStatus::TimeoutUnknown);
    CHECK_OUTCOME(fixture.actor.hostCommand(play, 0),
                  CommitResult::TimeoutUnknown,
                  RoomError::StorageTimeout);
    CHECK(fixture.actor.isLeader());
    CHECK(fixture.actor.state().controlRev == 0);
    CHECK(fixture.actor.state().phase == Phase::Scheduled);
    CHECK(!hasEntry(fixture.journal, "control"));

    CHECK_OUTCOME(fixture.actor.hostCommand(play, 0),
                  CommitResult::Committed,
                  RoomError::Ok);
    CHECK(fixture.actor.state().controlRev == 1);
}

void storageUnavailableRejects()
{
    Fixture fixture;
    CHECK_STATUS(fixture.init(), RoomError::Ok);
    CHECK_STATUS(fixture.actor.prepare(makePrepare(1, 1, 0)), RoomError::Ok);
    CHECK_STATUS(fixture.actor.scheduled(makeScheduled(1, 1)), RoomError::Ok);
    fixture.clearJournal();

    fixture.store.failNextCas(StoreStatus::Unavailable);
    CHECK_OUTCOME(fixture.actor.hostCommand(
                      makeCommand(1, 1, 11, 1, CommandType::Play), 0),
                  CommitResult::Rejected,
                  RoomError::StorageUnavailable);
    CHECK(fixture.actor.isLeader());
    CHECK(fixture.actor.state().controlRev == 0);
    CHECK(!hasEntry(fixture.journal, "control"));
}

void restartRestoresAndDeduplicates()
{
    Fixture first;
    CHECK_STATUS(first.init(), RoomError::Ok);
    CHECK_STATUS(first.actor.prepare(makePrepare(1, 1, 0)), RoomError::Ok);
    CHECK_STATUS(first.actor.scheduled(makeScheduled(1, 1)), RoomError::Ok);
    CHECK_OUTCOME(first.actor.hostCommand(makeCommand(1, 1, 100, 1, CommandType::Play), 0),
                  CommitResult::Committed,
                  RoomError::Ok);

    Journal secondJournal;
    RecordingPublisher secondPublisher(secondJournal);
    RoomActor second(kRoom, first.store, secondPublisher);
    CHECK_STATUS(second.load(), RoomError::Ok);
    CHECK(second.state().phase == Phase::Playing);
    CHECK(second.state().controlRev == 1);
    CHECK(second.state().maxHostSeq == 1);
    CHECK_STATUS(second.becomeLeader(2), RoomError::Ok);
    CHECK(second.epoch() == 2);

    const HostCommand retry = makeCommand(1, 1, 100, 1, CommandType::Play);
    HostCommandOutcome duplicate = second.hostCommand(retry, 0);
    CHECK_OUTCOME(duplicate, CommitResult::DuplicateCommitted, RoomError::Ok);
    CHECK(duplicate.controlRev == 1);
    CHECK(secondJournal.entries.empty());

    CHECK_OUTCOME(second.hostCommand(makeCommand(2, 1, 101, 2, CommandType::Pause), 0),
                  CommitResult::Committed,
                  RoomError::Ok);
    CHECK(second.state().controlRev == 2);
}

void membershipOnlyChangeSkipsCas()
{
    Fixture fixture;
    CHECK_STATUS(fixture.init(), RoomError::Ok);
    CHECK_STATUS(fixture.actor.prepare(makePrepare(1, 1, 0)), RoomError::Ok);
    CHECK_STATUS(fixture.actor.scheduled(makeScheduled(1, 1)), RoomError::Ok);
    const std::uint64_t revisionBefore = fixture.actor.revision();
    fixture.clearJournal();

    CHECK_STATUS(fixture.actor.addReplica(3), RoomError::Ok);
    CHECK(fixture.actor.revision() == revisionBefore);
    CHECK(!hasEntry(fixture.journal, "cas"));
    CHECK(fixture.actor.state().phase == Phase::Scheduled);
}

void preparingLateJoinCommitsMask()
{
    Fixture fixture;
    CHECK_STATUS(fixture.init(), RoomError::Ok);
    CHECK_STATUS(fixture.actor.prepare(makePrepare(1, 1, 0x01)), RoomError::Ok);
    fixture.clearJournal();

    CHECK_STATUS(fixture.actor.addReplica(1), RoomError::Ok);
    CHECK(fixture.actor.state().expectedMask == 0x03);
    CHECK(hasEntry(fixture.journal, "cas"));
}

void stopPublishesCompletionEvent()
{
    Fixture fixture;
    CHECK_STATUS(fixture.init(), RoomError::Ok);
    CHECK_STATUS(fixture.actor.prepare(makePrepare(1, 1, 0x01)), RoomError::Ok);
    CHECK_STATUS(fixture.actor.ready(makeReady(1, 1, 0)), RoomError::Ok);
    CHECK_STATUS(fixture.actor.scheduled(makeScheduled(1, 1)), RoomError::Ok);

    fixture.clearJournal();
    CHECK_OUTCOME(fixture.actor.hostCommand(
                      makeCommand(1, 1, 1, 1, CommandType::Stop), 0),
                  CommitResult::Committed,
                  RoomError::Ok);
    CHECK(fixture.actor.state().phase == Phase::Stopping);

    fixture.clearJournal();
    CHECK_STATUS(fixture.actor.stopped(makeStopped(1, 1, 0), Role::Replica, 0), RoomError::Ok);
    CHECK(fixture.actor.state().phase == Phase::Idle);
    CHECK(fixture.journal.entries ==
          std::vector<std::string>({"cas", "committed", "event"}));
    CHECK(fixture.publisher.events.back().type == RoomEventType::StopCompleted);
}

void recoveredStoppingRearmsTimeout()
{
    Fixture first;
    CHECK_STATUS(first.init(), RoomError::Ok);
    CHECK_STATUS(first.actor.prepare(makePrepare(1, 1, 0x01)), RoomError::Ok);
    CHECK_STATUS(first.actor.ready(makeReady(1, 1, 0)), RoomError::Ok);
    CHECK_STATUS(first.actor.scheduled(makeScheduled(1, 1)), RoomError::Ok);
    CHECK_OUTCOME(first.actor.hostCommand(makeCommand(1, 1, 1, 1, CommandType::Stop), 0),
                  CommitResult::Committed,
                  RoomError::Ok);
    CHECK(first.actor.state().phase == Phase::Stopping);

    Journal secondJournal;
    RecordingPublisher secondPublisher(secondJournal);
    RoomActor second(kRoom, first.store, secondPublisher);
    CHECK_STATUS(second.load(), RoomError::Ok);
    CHECK(second.state().phase == Phase::Stopping);
    CHECK_STATUS(second.becomeLeader(2), RoomError::Ok);

    // 恢复后计时器未武装，不能仅因当前时间很大就误判超时。
    CHECK_STATUS(second.pollTimeouts(10'000'000), RoomError::Ok);
    CHECK(second.state().phase == Phase::Stopping);

    CHECK_STATUS(second.rearmStopTimeout(1'000'000), RoomError::Ok);
    CHECK_STATUS(second.pollTimeouts(5'999'999), RoomError::Ok);
    CHECK(second.state().phase == Phase::Stopping);
    CHECK_STATUS(second.pollTimeouts(6'000'000), RoomError::StopAborted);
    CHECK(second.state().phase == Phase::Idle);
}

} // namespace

int main()
{
    freshLeader();
    commitBeforePublish();
    casConflictRollsBack();
    storageTimeoutRetriesSafely();
    storageUnavailableRejects();
    restartRestoresAndDeduplicates();
    membershipOnlyChangeSkipsCas();
    preparingLateJoinCommitsMask();
    stopPublishesCompletionEvent();
    recoveredStoppingRearmsTimeout();

    if (g_failures == 0) {
        std::printf("actor tests passed\n");
        return 0;
    }
    std::printf("actor tests failed: %d\n", g_failures);
    return 1;
}
