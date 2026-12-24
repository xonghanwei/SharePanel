#include <cstdint>
#include <cstdio>
#include <string>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/room/BarrierTracker.h"
#include "syncplayer/room/RoomStateMachine.h"

using namespace syncplayer::protocol;
using namespace syncplayer::room;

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

Prepare makePrepare(Epoch epoch,
                    PlaybackId playbackId,
                    std::uint8_t expectedMask,
                    const std::string& lightingHash = {},
                    const std::string& lightingId = {})
{
    Prepare prepare;
    prepare.epoch = epoch;
    prepare.playbackId = playbackId;
    prepare.materialId = "material-1";
    prepare.materialHash = kHash;
    prepare.lightingHash = lightingHash;
    prepare.lightingId = lightingId;
    prepare.playlistRevision = 1;
    prepare.startPositionUs = 0;
    prepare.expectedMask = expectedMask;
    return prepare;
}

Ready makeReady(Epoch epoch,
                PlaybackId playbackId,
                SessionId sessionId,
                bool ready = true,
                const std::string& lightingHash = {},
                const std::string& lightingId = {})
{
    Ready message;
    message.auth = AuthBlock{kRoom, Role::Replica, sessionId, 0x1234};
    message.epoch = epoch;
    message.playbackId = playbackId;
    message.materialHash = kHash;
    message.lightingHash = lightingHash;
    message.lightingId = lightingId;
    message.ready = ready;
    return message;
}

Stopped makeStopped(Epoch epoch,
                    PlaybackId playbackId,
                    SessionId sessionId,
                    StopReason reason = StopReason::Normal)
{
    Stopped message;
    message.auth = AuthBlock{kRoom, Role::Replica, sessionId, 0x1234};
    message.epoch = epoch;
    message.playbackId = playbackId;
    message.reason = reason;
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

RoomStateMachine makeMachine(std::size_t dedupCapacity = kDefaultDedupCapacity)
{
    RoomStateMachine machine(kRoom, dedupCapacity);
    machine.adoptEpoch(1);
    machine.setLeader(true);
    return machine;
}

std::uint8_t sessionBit(SessionId sessionId)
{
    return static_cast<std::uint8_t>(1u << sessionId);
}

RoomStateMachine scheduledRoom(std::uint8_t expectedMask = 0)
{
    RoomStateMachine machine = makeMachine();
    machine.onPrepare(makePrepare(1, 1, expectedMask));
    for (SessionId sessionId = 0; sessionId <= kMaxReplicaSessionId; ++sessionId) {
        if ((expectedMask & sessionBit(sessionId)) != 0) {
            machine.onReady(makeReady(1, 1, sessionId));
        }
    }
    machine.onScheduled(makeScheduled(1, 1));
    return machine;
}

int countEvents(const RoomStateMachine& machine, RoomEventType type)
{
    int count = 0;
    for (const RoomEvent& event : machine.events()) {
        if (event.type == type) {
            ++count;
        }
    }
    return count;
}

void barrierZeroExpected()
{
    BarrierTracker barrier;
    barrier.reset(1, 1, 0);
    CHECK(barrier.satisfied());
    CHECK(barrier.missingMask() == 0);
    CHECK(barrier.receivedMask() == 0);
    CHECK_STATUS(barrier.acknowledge(0, 1, 1), RoomError::SessionNotExpected);
}

void barrierBit7()
{
    BarrierTracker barrier;
    barrier.reset(1, 1, 0x80);
    CHECK(!barrier.satisfied());
    CHECK(barrier.missingMask() == 0x80);
    CHECK_STATUS(barrier.acknowledge(7, 1, 1), RoomError::Ok);
    CHECK(barrier.receivedMask() == 0x80);
    CHECK(barrier.satisfied());
}

void barrierDuplicateAndStaleIds()
{
    BarrierTracker barrier;
    barrier.reset(1, 9, 0x01);
    CHECK_STATUS(barrier.acknowledge(0, 0, 9), RoomError::StaleEpoch);
    CHECK_STATUS(barrier.acknowledge(0, 1, 8), RoomError::StalePlayback);
    CHECK_STATUS(barrier.acknowledge(0, 1, 9), RoomError::Ok);
    CHECK_STATUS(barrier.acknowledge(0, 1, 9), RoomError::Ok);
    CHECK(barrier.receivedMask() == 0x01);
    CHECK(barrier.satisfied());
}

void barrierResizeAndRevoke()
{
    BarrierTracker barrier;
    barrier.reset(1, 1, 0x05);
    CHECK_STATUS(barrier.acknowledge(0, 1, 1), RoomError::Ok);
    barrier.setExpectedMask(0x03);
    CHECK(barrier.expectedMask() == 0x03);
    CHECK(barrier.receivedMask() == 0x01);
    CHECK(barrier.missingMask() == 0x02);
    CHECK(!barrier.satisfied());

    barrier.revoke(0);
    CHECK(barrier.expectedMask() == 0x02);
    CHECK(barrier.receivedMask() == 0x00);
    CHECK(!barrier.satisfied());

    barrier.revoke(1);
    CHECK(barrier.expectedMask() == 0x00);
    CHECK(barrier.satisfied());
}

void rejectsNonLeader()
{
    RoomStateMachine machine(kRoom);
    machine.adoptEpoch(1);
    CHECK_STATUS(machine.onPrepare(makePrepare(1, 1, 0)), RoomError::NotLeader);
    CHECK(machine.state().phase == Phase::Idle);
}

void prepareTransitions()
{
    RoomStateMachine machine = makeMachine();
    CHECK(machine.state().phase == Phase::Idle);
    CHECK_STATUS(machine.onPrepare(makePrepare(1, 1, 0x05)), RoomError::Ok);
    CHECK(machine.state().phase == Phase::Preparing);
    CHECK(machine.state().playbackId == 1);
    CHECK(machine.state().expectedMask == 0x05);
    CHECK(machine.state().readyMask == 0);
    CHECK(machine.state().materialHash == kHash);
    CHECK(countEvents(machine, RoomEventType::AllReady) == 0);
}

void rejectsStaleAndFutureEpoch()
{
    RoomStateMachine machine = makeMachine();
    CHECK_STATUS(machine.onPrepare(makePrepare(0, 1, 0)), RoomError::StaleEpoch);
    CHECK_STATUS(machine.onPrepare(makePrepare(2, 1, 0)), RoomError::EpochMismatch);
    CHECK_STATUS(machine.onPrepare(makePrepare(1, 1, 0)), RoomError::Ok);
}

void readyBarrierFlow()
{
    RoomStateMachine machine = makeMachine();
    CHECK_STATUS(machine.onPrepare(makePrepare(1, 1, 0x05)), RoomError::Ok);

    CHECK_STATUS(machine.onReady(makeReady(1, 1, 0)), RoomError::Ok);
    CHECK(machine.state().readyMask == 0x01);
    CHECK(countEvents(machine, RoomEventType::AllReady) == 0);
    CHECK_STATUS(machine.onScheduled(makeScheduled(1, 1)), RoomError::BarrierIncomplete);
    CHECK(machine.state().phase == Phase::Preparing);

    CHECK_STATUS(machine.onReady(makeReady(1, 1, 2)), RoomError::Ok);
    CHECK(machine.state().readyMask == 0x05);
    CHECK(countEvents(machine, RoomEventType::AllReady) == 1);

    CHECK_STATUS(machine.onScheduled(makeScheduled(1, 1, 4242)), RoomError::Ok);
    CHECK(machine.state().phase == Phase::Scheduled);
    CHECK(machine.state().startAtHostMonoUs == 4242);
}

void readyRejections()
{
    RoomStateMachine machine = makeMachine();
    machine.onPrepare(makePrepare(1, 1, 0x01));

    CHECK_STATUS(machine.onReady(makeReady(1, 1, 1)), RoomError::SessionNotExpected);

    Ready wrongHash = makeReady(1, 1, 0);
    wrongHash.materialHash = std::string(64, 'b');
    CHECK_STATUS(machine.onReady(wrongHash), RoomError::MaterialMismatch);
    CHECK(machine.state().readyMask == 0);

    CHECK_STATUS(machine.onReady(makeReady(1, 1, 0)), RoomError::Ok);
    CHECK(machine.state().readyMask == 0x01);

    CHECK_STATUS(machine.onReady(makeReady(1, 1, 0, false)), RoomError::Ok);
    CHECK(machine.state().readyMask == 0);
    CHECK_STATUS(machine.onScheduled(makeScheduled(1, 1)), RoomError::BarrierIncomplete);
}

void lightingHashValidation()
{
    const std::string lightingA(64, 'c');
    const std::string lightingB(64, 'd');

    // 一致 → 通过。
    RoomStateMachine consistent = makeMachine();
    CHECK_STATUS(consistent.onPrepare(makePrepare(1, 1, 0x01, lightingA)), RoomError::Ok);
    CHECK(consistent.state().lightingHash == lightingA);
    CHECK_STATUS(consistent.onReady(makeReady(1, 1, 0, true, lightingA)), RoomError::Ok);
    CHECK(consistent.state().readyMask == 0x01);

    // 不一致 → LightingMismatch，且不污染屏障。
    RoomStateMachine mismatch = makeMachine();
    CHECK_STATUS(mismatch.onPrepare(makePrepare(1, 1, 0x01, lightingA)), RoomError::Ok);
    CHECK_STATUS(mismatch.onReady(makeReady(1, 1, 0, true, lightingB)),
                 RoomError::LightingMismatch);
    CHECK(mismatch.state().readyMask == 0);
    CHECK_STATUS(mismatch.onReady(makeReady(1, 1, 0, true, lightingA)), RoomError::Ok);

    // 空值跳过：任一侧未提供灯光哈希时不校验。
    RoomStateMachine emptyReady = makeMachine();
    emptyReady.onPrepare(makePrepare(1, 1, 0x01, lightingA));
    CHECK_STATUS(emptyReady.onReady(makeReady(1, 1, 0, true, "")), RoomError::Ok);

    RoomStateMachine emptyPrepare = makeMachine();
    emptyPrepare.onPrepare(makePrepare(1, 1, 0x01, ""));
    CHECK_STATUS(emptyPrepare.onReady(makeReady(1, 1, 0, true, lightingA)), RoomError::Ok);

    // lightingId 不一致同样触发 LightingMismatch。
    RoomStateMachine idMismatch = makeMachine();
    CHECK_STATUS(idMismatch.onPrepare(makePrepare(1, 1, 0x01, lightingA, "lg-a")),
                 RoomError::Ok);
    CHECK(idMismatch.state().lightingId == "lg-a");
    CHECK_STATUS(idMismatch.onReady(makeReady(1, 1, 0, true, lightingA, "lg-b")),
                 RoomError::LightingMismatch);
    CHECK_STATUS(idMismatch.onReady(makeReady(1, 1, 0, true, lightingA, "lg-a")),
                 RoomError::Ok);
}

void bit7MaskThroughMachine()
{
    RoomStateMachine machine = makeMachine();
    machine.onPrepare(makePrepare(1, 1, 0x80));
    CHECK_STATUS(machine.onReady(makeReady(1, 1, 7)), RoomError::Ok);
    CHECK(machine.state().readyMask == 0x80);
    CHECK(countEvents(machine, RoomEventType::AllReady) == 1);
    CHECK_STATUS(machine.onScheduled(makeScheduled(1, 1)), RoomError::Ok);
}

void lateJoinSemantics()
{
    RoomStateMachine machine = makeMachine();
    machine.addReplica(0);
    machine.onPrepare(makePrepare(1, 1, 0x01));

    CHECK_STATUS(machine.addReplica(1), RoomError::Ok);
    CHECK(machine.state().expectedMask == 0x03);
    CHECK_STATUS(machine.addReplica(1), RoomError::Ok);
    CHECK(machine.state().expectedMask == 0x03);

    machine.onReady(makeReady(1, 1, 0));
    machine.onReady(makeReady(1, 1, 1));
    CHECK(countEvents(machine, RoomEventType::AllReady) == 1);
    CHECK_STATUS(machine.onScheduled(makeScheduled(1, 1)), RoomError::Ok);

    CHECK_STATUS(machine.addReplica(2), RoomError::Ok);
    CHECK(machine.state().expectedMask == 0x03);
    CHECK(machine.state().phase == Phase::Scheduled);

    CHECK_STATUS(machine.addReplica(8), RoomError::SessionInvalid);
}

void removeReplicaCompletesBarrier()
{
    RoomStateMachine machine = makeMachine();
    machine.addReplica(0);
    machine.addReplica(1);
    machine.onPrepare(makePrepare(1, 1, 0x03));
    machine.onReady(makeReady(1, 1, 0));
    CHECK(countEvents(machine, RoomEventType::AllReady) == 0);

    CHECK_STATUS(machine.removeReplica(1, 0), RoomError::Ok);
    CHECK(machine.state().expectedMask == 0x01);
    CHECK(machine.state().readyMask == 0x01);
    CHECK(countEvents(machine, RoomEventType::AllReady) == 1);
}

void stopBarrierFlow()
{
    RoomStateMachine machine = scheduledRoom(0x05);
    HostCommand stop = makeCommand(1, 1, 1, 1, CommandType::Stop);

    CHECK_OUTCOME(machine.onHostCommand(stop, 0), CommitResult::Committed, RoomError::Ok);
    CHECK(machine.state().phase == Phase::Stopping);
    CHECK(machine.state().stoppedMask == 0);

    CHECK_STATUS(machine.onStopped(makeStopped(1, 1, 0), Role::Replica, 0), RoomError::Ok);
    CHECK(machine.state().phase == Phase::Stopping);
    CHECK(machine.state().stoppedMask == 0x01);

    CHECK_STATUS(machine.onStopped(makeStopped(1, 1, 2), Role::Replica, 0), RoomError::Ok);
    CHECK(machine.state().phase == Phase::Idle);
    CHECK(machine.state().expectedMask == 0);
    CHECK(countEvents(machine, RoomEventType::StopCompleted) == 1);

    RoomStateMachine immediate = scheduledRoom(0);
    CHECK_OUTCOME(immediate.onHostCommand(makeCommand(1, 1, 1, 1, CommandType::Stop), 0),
                  CommitResult::Committed,
                  RoomError::Ok);
    CHECK(immediate.state().phase == Phase::Idle);
    CHECK(countEvents(immediate, RoomEventType::StopCompleted) == 1);
}

void stopTimeoutAborted()
{
    RoomStateMachine machine = scheduledRoom(0x01);
    machine.setStopBarrierTimeout(1000);
    CHECK_OUTCOME(machine.onHostCommand(makeCommand(1, 1, 1, 1, CommandType::Stop), 5000),
                  CommitResult::Committed,
                  RoomError::Ok);
    CHECK(machine.state().phase == Phase::Stopping);

    CHECK_STATUS(machine.pollTimeouts(5999), RoomError::Ok);
    CHECK(machine.state().phase == Phase::Stopping);

    CHECK_STATUS(machine.pollTimeouts(6000), RoomError::StopAborted);
    CHECK(machine.state().phase == Phase::Idle);
    CHECK(countEvents(machine, RoomEventType::StopAborted) == 1);
    CHECK(!machine.events().empty());
    CHECK(machine.events().back().reason == StopReason::Aborted);
}

void stopAbortedByReplica()
{
    RoomStateMachine machine = scheduledRoom(0x01);
    CHECK_OUTCOME(machine.onHostCommand(makeCommand(1, 1, 1, 1, CommandType::Stop), 0),
                  CommitResult::Committed,
                  RoomError::Ok);

    CHECK_STATUS(machine.onStopped(makeStopped(1, 1, 0, StopReason::Aborted), Role::Replica, 0),
                 RoomError::Ok);
    CHECK(machine.state().phase == Phase::Idle);
    CHECK(countEvents(machine, RoomEventType::StopAborted) == 1);
}

void prepareWhileStoppingRejected()
{
    RoomStateMachine machine = scheduledRoom(0x01);
    machine.onHostCommand(makeCommand(1, 1, 1, 1, CommandType::Stop), 0);
    CHECK(machine.state().phase == Phase::Stopping);
    CHECK_STATUS(machine.onPrepare(makePrepare(1, 2, 0x01)), RoomError::InvalidPhase);
    CHECK(machine.state().phase == Phase::Stopping);
}

void stalePlaybackRejected()
{
    RoomStateMachine machine = scheduledRoom(0);
    machine.onHostCommand(makeCommand(1, 1, 1, 1, CommandType::Stop), 0);
    CHECK(machine.state().phase == Phase::Idle);
    CHECK_STATUS(machine.onPrepare(makePrepare(1, 1, 0)), RoomError::StalePlayback);

    RoomStateMachine preparing = makeMachine();
    preparing.onPrepare(makePrepare(1, 3, 0x01));
    CHECK_STATUS(preparing.onReady(makeReady(1, 2, 0)), RoomError::StalePlayback);
    CHECK_STATUS(preparing.onScheduled(makeScheduled(1, 2)), RoomError::StalePlayback);
}

void duplicateOperation()
{
    RoomStateMachine machine = scheduledRoom(0);
    HostCommand play = makeCommand(1, 1, 100, 1, CommandType::Play);

    CHECK_OUTCOME(machine.onHostCommand(play, 0), CommitResult::Committed, RoomError::Ok);
    CHECK(machine.state().controlRev == 1);
    CHECK(machine.dedupEntries().size() == 1);

    HostCommandOutcome retry = machine.onHostCommand(play, 0);
    CHECK_OUTCOME(retry, CommitResult::DuplicateCommitted, RoomError::Ok);
    CHECK(retry.controlRev == 1);
    CHECK(machine.state().controlRev == 1);
    CHECK(machine.dedupEntries().size() == 1);

    HostCommand conflict = makeCommand(1, 1, 100, 1, CommandType::Seek, 5000);
    CHECK_OUTCOME(machine.onHostCommand(conflict, 0),
                  CommitResult::Rejected,
                  RoomError::DuplicatePayloadConflict);
    CHECK(machine.state().controlRev == 1);
    CHECK(machine.dedupEntries().size() == 1);
}

void hostSeqMonotonic()
{
    RoomStateMachine machine = scheduledRoom(0);
    CHECK_OUTCOME(machine.onHostCommand(makeCommand(1, 1, 1, 5, CommandType::Play), 0),
                  CommitResult::Committed,
                  RoomError::Ok);
    CHECK_OUTCOME(machine.onHostCommand(makeCommand(1, 1, 2, 4, CommandType::Pause), 0),
                  CommitResult::Rejected,
                  RoomError::StaleHostSeq);
    CHECK_OUTCOME(machine.onHostCommand(makeCommand(1, 1, 3, 5, CommandType::Pause), 0),
                  CommitResult::Rejected,
                  RoomError::StaleHostSeq);
    CHECK_OUTCOME(machine.onHostCommand(makeCommand(1, 1, 4, 6, CommandType::Pause), 0),
                  CommitResult::Committed,
                  RoomError::Ok);
    CHECK(machine.state().maxHostSeq == 6);
}

void controlRevMonotonic()
{
    RoomStateMachine machine = scheduledRoom(0);
    HostCommandOutcome play =
        machine.onHostCommand(makeCommand(1, 1, 1, 1, CommandType::Play), 0);
    CHECK_OUTCOME(play, CommitResult::Committed, RoomError::Ok);
    CHECK(play.controlRev == 1);

    HostCommandOutcome pause =
        machine.onHostCommand(makeCommand(1, 1, 2, 2, CommandType::Pause), 0);
    CHECK_OUTCOME(pause, CommitResult::Committed, RoomError::Ok);
    CHECK(pause.controlRev == 2);

    HostCommandOutcome volume =
        machine.onHostCommand(makeCommand(1, 1, 3, 3, CommandType::Volume, 50), 0);
    CHECK_OUTCOME(volume, CommitResult::Committed, RoomError::Ok);
    CHECK(volume.controlRev == 3);
    CHECK(machine.state().volume == 50);

    HostCommandOutcome badVolume =
        machine.onHostCommand(makeCommand(1, 1, 4, 4, CommandType::Volume, 101), 0);
    CHECK_OUTCOME(badVolume, CommitResult::Rejected, RoomError::InvalidCommand);
    CHECK(machine.state().controlRev == 3);
}

void epochAdoptionAndDedup()
{
    RoomStateMachine machine = scheduledRoom(0);
    CHECK_OUTCOME(machine.onHostCommand(makeCommand(1, 1, 1, 1, CommandType::Play), 0),
                  CommitResult::Committed,
                  RoomError::Ok);

    CHECK_STATUS(machine.adoptEpoch(2), RoomError::Ok);
    CHECK_STATUS(machine.adoptEpoch(2), RoomError::StaleEpoch);
    CHECK(machine.state().epoch == 2);

    HostCommandOutcome retry =
        machine.onHostCommand(makeCommand(1, 1, 1, 1, CommandType::Play), 0);
    CHECK_OUTCOME(retry, CommitResult::DuplicateCommitted, RoomError::Ok);
    CHECK(retry.controlRev == 1);

    CHECK_OUTCOME(machine.onHostCommand(makeCommand(1, 1, 2, 2, CommandType::Pause), 0),
                  CommitResult::Rejected,
                  RoomError::StaleEpoch);
    CHECK_OUTCOME(machine.onHostCommand(makeCommand(3, 1, 3, 3, CommandType::Pause), 0),
                  CommitResult::Rejected,
                  RoomError::EpochMismatch);
    CHECK_OUTCOME(machine.onHostCommand(makeCommand(2, 1, 4, 4, CommandType::Pause), 0),
                  CommitResult::Committed,
                  RoomError::Ok);
}

void dedupIsBounded()
{
    RoomStateMachine machine = makeMachine(2);
    machine.onPrepare(makePrepare(1, 1, 0));
    machine.onScheduled(makeScheduled(1, 1));

    machine.onHostCommand(makeCommand(1, 1, 1, 1, CommandType::Play), 0);
    machine.onHostCommand(makeCommand(1, 1, 2, 2, CommandType::Pause), 0);
    machine.onHostCommand(makeCommand(1, 1, 3, 3, CommandType::Play), 0);
    CHECK(machine.dedupEntries().size() == 2);

    CHECK_OUTCOME(machine.onHostCommand(makeCommand(1, 1, 1, 1, CommandType::Play), 0),
                  CommitResult::Rejected,
                  RoomError::StaleHostSeq);
}

void hostSnapshotPhases()
{
    RoomStateMachine machine = scheduledRoom(0);

    HostPlaybackSnapshot snapshot;
    snapshot.epoch = 1;
    snapshot.playbackId = 1;
    snapshot.controlRev = 0;
    snapshot.playing = true;
    snapshot.positionUs = 500;
    snapshot.volume = 80;
    snapshot.muted = false;

    CHECK_STATUS(machine.onHostSnapshot(snapshot), RoomError::Ok);
    CHECK(machine.state().phase == Phase::Playing);
    CHECK(machine.state().playing);
    CHECK(machine.state().positionUs == 500);

    snapshot.playing = false;
    CHECK_STATUS(machine.onHostSnapshot(snapshot), RoomError::Ok);
    CHECK(machine.state().phase == Phase::Paused);
    CHECK(!machine.state().playing);

    snapshot.controlRev = 5;
    CHECK_STATUS(machine.onHostSnapshot(snapshot), RoomError::Ok);
    CHECK(machine.state().controlRev == 5);

    HostPlaybackSnapshot stale = snapshot;
    stale.controlRev = 4;
    CHECK_STATUS(machine.onHostSnapshot(stale), RoomError::StaleControlRev);
}

} // namespace

int main()
{
    barrierZeroExpected();
    barrierBit7();
    barrierDuplicateAndStaleIds();
    barrierResizeAndRevoke();

    rejectsNonLeader();
    prepareTransitions();
    rejectsStaleAndFutureEpoch();
    readyBarrierFlow();
    readyRejections();
    lightingHashValidation();
    bit7MaskThroughMachine();
    lateJoinSemantics();
    removeReplicaCompletesBarrier();
    stopBarrierFlow();
    stopTimeoutAborted();
    stopAbortedByReplica();
    prepareWhileStoppingRejected();
    stalePlaybackRejected();
    duplicateOperation();
    hostSeqMonotonic();
    controlRevMonotonic();
    epochAdoptionAndDedup();
    dedupIsBounded();
    hostSnapshotPhases();

    if (g_failures == 0) {
        std::printf("room tests passed\n");
        return 0;
    }
    std::printf("room tests failed: %d\n", g_failures);
    return 1;
}
