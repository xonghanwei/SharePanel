#include "syncplayer/room/RoomActor.h"

#include <deque>
#include <string>
#include <utility>

#include "syncplayer/storage/StateCodec.h"

namespace syncplayer::room {
namespace {

RoomStatus notLeader()
{
    return {RoomError::NotLeader, "节点不是 leader"};
}

RoomError storageErrorFor(storage::StoreStatus status)
{
    switch (status) {
    case storage::StoreStatus::Ok:
    case storage::StoreStatus::NotFound:
        return RoomError::Ok;
    case storage::StoreStatus::Conflict:
        return RoomError::StorageConflict;
    case storage::StoreStatus::NotLeader:
        return RoomError::NotLeader;
    case storage::StoreStatus::TimeoutUnknown:
        return RoomError::StorageTimeout;
    case storage::StoreStatus::Unavailable:
        return RoomError::StorageUnavailable;
    case storage::StoreStatus::Corrupt:
        return RoomError::StorageCorrupt;
    }
    return RoomError::StorageUnavailable;
}

protocol::CommitResult commitResultFor(RoomError error)
{
    switch (error) {
    case RoomError::StorageConflict:
    case RoomError::NotLeader:
        return protocol::CommitResult::NotLeader;
    case RoomError::StorageTimeout:
        return protocol::CommitResult::TimeoutUnknown;
    default:
        return protocol::CommitResult::Rejected;
    }
}

bool decodePayload(const std::vector<std::uint8_t>& payload,
                   RoomId roomId,
                   RoomState& state,
                   std::deque<DedupEntry>& dedup,
                   std::string& detail)
{
    if (!storage::decodeRoomState(payload, state, dedup, detail)) {
        return false;
    }
    if (state.roomId != roomId) {
        detail = "状态快照 roomId 与 actor 不一致";
        return false;
    }
    return true;
}

} // namespace

RoomActor::RoomActor(RoomId roomId,
                     storage::IRoomStateStore& store,
                     IRoomPublisher& publisher,
                     std::size_t dedupCapacity)
    : roomId_(roomId)
    , store_(store)
    , publisher_(publisher)
    , dedupCapacity_(dedupCapacity == 0 ? 1 : dedupCapacity)
    , machine_(roomId, dedupCapacity == 0 ? 1 : dedupCapacity)
{
}

RoomStatus RoomActor::load()
{
    leader_ = false;
    leaderRevision_ = 0;
    revision_ = 0;
    lastPayload_.clear();
    hasCommittedState_ = false;
    machine_ = RoomStateMachine(roomId_, dedupCapacity_);

    storage::StoreLoadResult result = store_.load(roomId_);
    if (result.status == storage::StoreStatus::NotFound) {
        return {};
    }
    if (result.status != storage::StoreStatus::Ok) {
        return {storageErrorFor(result.status), result.detail};
    }

    RoomState state;
    std::deque<DedupEntry> dedup;
    std::string detail;
    if (!decodePayload(result.payload, roomId_, state, dedup, detail)) {
        return {RoomError::StorageCorrupt, detail};
    }

    RoomStatus restored = machine_.restore(state, dedup);
    if (!restored.ok()) {
        return restored;
    }
    revision_ = result.revision;
    lastPayload_ = std::move(result.payload);
    hasCommittedState_ = true;
    return {};
}

RoomStatus RoomActor::becomeLeader(Epoch epoch, std::uint64_t leaderRevision)
{
    if (epoch <= machine_.state().epoch) {
        return {RoomError::StaleEpoch, "epoch 必须严格大于已加载任期"};
    }

    RoomStateMachine candidate = machine_;
    RoomStatus adopted = candidate.adoptEpoch(epoch);
    if (!adopted.ok()) {
        return adopted;
    }

    RoomStatus persisted = persistAndInstall(candidate);
    if (!persisted.ok()) {
        return persisted;
    }

    leader_ = true;
    leaderRevision_ = leaderRevision;
    machine_.setLeader(true);
    return {};
}

void RoomActor::stepDown()
{
    leader_ = false;
    machine_.setLeader(false);
}

RoomStatus RoomActor::addReplica(SessionId sessionId)
{
    if (!leader_) {
        return notLeader();
    }
    RoomStateMachine candidate = machine_;
    RoomStatus status = candidate.addReplica(sessionId);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(candidate);
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::removeReplica(SessionId sessionId, MonoUs nowMonoUs)
{
    if (!leader_) {
        return notLeader();
    }
    RoomStateMachine candidate = machine_;
    RoomStatus status = candidate.removeReplica(sessionId, nowMonoUs);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(candidate);
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::removeHost()
{
    if (!leader_) {
        return notLeader();
    }
    RoomStateMachine candidate = machine_;
    RoomStatus status = candidate.removeHost();
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(candidate);
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::resetRoom()
{
    if (!leader_) {
        return notLeader();
    }
    RoomStateMachine candidate(roomId_, dedupCapacity_);
    const RoomStatus adopted = candidate.adoptEpoch(machine_.state().epoch + 1);
    if (!adopted.ok()) {
        return adopted;
    }
    const RoomStatus status = persistAndInstall(candidate);
    if (!status.ok()) {
        return status;
    }
    machine_.setLeader(true);
    publishCommitted();
    return {};
}

RoomStatus RoomActor::prepare(const protocol::Prepare& prepare)
{
    if (!leader_) {
        return notLeader();
    }
    RoomStateMachine candidate = machine_;
    RoomStatus status = candidate.onPrepare(prepare);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(candidate);
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::ready(const protocol::Ready& ready)
{
    if (!leader_) {
        return notLeader();
    }
    RoomStateMachine candidate = machine_;
    RoomStatus status = candidate.onReady(ready);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(candidate);
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::scheduled(const protocol::Scheduled& scheduled)
{
    if (!leader_) {
        return notLeader();
    }
    RoomStateMachine candidate = machine_;
    RoomStatus status = candidate.onScheduled(scheduled);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(candidate);
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::stopped(const protocol::Stopped& stopped,
                              protocol::Role role,
                              MonoUs nowMonoUs)
{
    if (!leader_) {
        return notLeader();
    }
    RoomStateMachine candidate = machine_;
    RoomStatus status = candidate.onStopped(stopped, role, nowMonoUs);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(candidate);
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::hostSnapshot(const protocol::HostPlaybackSnapshot& snapshot)
{
    if (!leader_) {
        return notLeader();
    }
    RoomStateMachine candidate = machine_;
    RoomStatus status = candidate.onHostSnapshot(snapshot);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(candidate);
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

HostCommandOutcome RoomActor::hostCommand(const protocol::HostCommand& command,
                                          MonoUs nowMonoUs)
{
    HostCommandOutcome outcome;
    outcome.epoch = machine_.state().epoch;
    outcome.playbackId = machine_.state().playbackId;
    if (!leader_) {
        outcome.error = RoomError::NotLeader;
        return outcome;
    }

    RoomStateMachine candidate = machine_;
    outcome = candidate.onHostCommand(command, nowMonoUs);
    if (outcome.result != protocol::CommitResult::Committed) {
        return outcome;
    }

    RoomStatus status = persistAndInstall(candidate);
    if (!status.ok()) {
        if (status.code == RoomError::StorageTimeout) {
            // 超时后已重新加载；若同 ID 已提交则返回原结果，否则让主播重试。
            RoomStateMachine retryMachine = machine_;
            HostCommandOutcome retried = retryMachine.onHostCommand(command, nowMonoUs);
            if (retried.result == protocol::CommitResult::DuplicateCommitted ||
                retried.result == protocol::CommitResult::Rejected) {
                return retried;
            }
            outcome.result = protocol::CommitResult::TimeoutUnknown;
            outcome.error = RoomError::StorageTimeout;
            return outcome;
        }
        outcome.result = commitResultFor(status.code);
        outcome.error = status.code;
        return outcome;
    }

    protocol::ControlEvent control;
    control.epoch = machine_.state().epoch;
    control.playbackId = machine_.state().playbackId;
    control.controlRev = outcome.controlRev;
    control.operationId = command.operationId;
    control.hostSeq = command.hostSeq;
    control.command = command.command;
    control.value = command.value;
    publishCommitted(&control);
    return outcome;
}

RoomStatus RoomActor::pollTimeouts(MonoUs nowMonoUs)
{
    if (!leader_) {
        return {};
    }
    RoomStateMachine candidate = machine_;
    RoomStatus status = candidate.pollTimeouts(nowMonoUs);
    if (status.code != RoomError::StopAborted) {
        return status;
    }
    RoomStatus persisted = persistAndInstall(candidate);
    if (!persisted.ok()) {
        return persisted;
    }
    publishCommitted();
    return status;
}

RoomStatus RoomActor::rearmStopTimeout(MonoUs nowMonoUs)
{
    if (!leader_) {
        return notLeader();
    }
    machine_.rearmStopTimeout(nowMonoUs);
    return {};
}

RoomStatus RoomActor::persistAndInstall(RoomStateMachine& candidate)
{
    std::vector<std::uint8_t> payload;
    if (!storage::encodeRoomState(candidate.state(), candidate.dedupEntries(), payload)) {
        return {RoomError::StorageCorrupt, "状态快照编码失败"};
    }

    if (hasCommittedState_ && payload == lastPayload_) {
        machine_ = candidate;
        return {};
    }

    storage::RoomCasRequest request;
    request.roomId = roomId_;
    request.expectedRevision = revision_;
    request.epoch = candidate.state().epoch;
    request.leaderRevision = leaderRevision_;
    request.payload = payload;

    storage::StoreResult result = store_.compareAndSwap(request);
    if (result.status == storage::StoreStatus::Ok) {
        revision_ = result.revision;
        lastPayload_ = std::move(payload);
        hasCommittedState_ = true;
        machine_ = std::move(candidate);
        return {};
    }
    if (result.status == storage::StoreStatus::TimeoutUnknown) {
        reloadAfterTimeout();
        return {RoomError::StorageTimeout,
                result.detail.empty() ? "存储 CAS 超时" : result.detail};
    }
    return storeFailure(result);
}

void RoomActor::publishCommitted(const protocol::ControlEvent* control)
{
    publisher_.publishCommitted(machine_.state());
    for (const RoomEvent& event : machine_.events()) {
        publisher_.publishEvent(event);
    }
    machine_.clearEvents();
    if (control != nullptr) {
        publisher_.publishControl(*control);
    }
}

void RoomActor::reloadAfterTimeout()
{
    storage::StoreLoadResult result = store_.load(roomId_);
    if (result.status != storage::StoreStatus::Ok) {
        return;
    }

    RoomState state;
    std::deque<DedupEntry> dedup;
    std::string detail;
    if (!decodePayload(result.payload, roomId_, state, dedup, detail)) {
        return;
    }

    const Epoch previousEpoch = machine_.state().epoch;
    RoomStatus restored = machine_.restore(state, dedup);
    if (!restored.ok()) {
        return;
    }
    revision_ = result.revision;
    lastPayload_ = std::move(result.payload);
    hasCommittedState_ = true;

    if (leader_) {
        if (state.epoch > previousEpoch) {
            // 存储中已有更高任期，另一个 leader 已提交；立即停写。
            stepDown();
        } else {
            machine_.setLeader(true);
        }
    }
}

RoomStatus RoomActor::storeFailure(const storage::StoreResult& result)
{
    switch (result.status) {
    case storage::StoreStatus::Ok:
        return {};
    case storage::StoreStatus::Conflict:
        stepDown();
        return {RoomError::StorageConflict, result.detail};
    case storage::StoreStatus::NotLeader:
        stepDown();
        return {RoomError::NotLeader, result.detail};
    case storage::StoreStatus::TimeoutUnknown:
        return {RoomError::StorageTimeout, result.detail};
    case storage::StoreStatus::Unavailable:
        return {RoomError::StorageUnavailable, result.detail};
    case storage::StoreStatus::Corrupt:
        return {RoomError::StorageCorrupt, result.detail};
    case storage::StoreStatus::NotFound:
        return {RoomError::StorageUnavailable, result.detail};
    }
    return {RoomError::StorageUnavailable, result.detail};
}

} // namespace syncplayer::room
