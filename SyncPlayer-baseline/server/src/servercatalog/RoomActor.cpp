#include "syncplayer/servercatalog/RoomActor.h"

#include <deque>
#include <string>
#include <utility>

#include "syncplayer/servercatalog/FollowRoom.h"
#include "syncplayer/servercatalog/ServerStateCodec.h"

namespace syncplayer::servercatalog {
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
    if (!decodeRoomState(payload, state, dedup, detail)) {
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
    , machine_(makeMachine(roomId, 1, dedupCapacity == 0 ? 1 : dedupCapacity))
{
}

std::unique_ptr<IRoomMachine> RoomActor::makeMachine(RoomId roomId,
                                                     std::uint8_t syncStrictness,
                                                     std::size_t dedupCapacity)
{
    if (syncStrictness == 0) {
        return std::make_unique<FollowRoom>(roomId, dedupCapacity);
    }
    return std::make_unique<RoomStateMachine>(roomId, dedupCapacity);
}

RoomStatus RoomActor::load()
{
    leader_ = false;
    leaderRevision_ = 0;
    revision_ = 0;
    lastPayload_.clear();
    hasCommittedState_ = false;
    machine_ = makeMachine(roomId_, 1, dedupCapacity_);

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

    machine_ = makeMachine(roomId_, state.syncStrictness, dedupCapacity_);
    RoomStatus restored = machine_->restore(state, dedup);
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
    if (epoch <= machine_->state().epoch) {
        return {RoomError::StaleEpoch, "epoch 必须严格大于已加载任期"};
    }

    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus adopted = candidate->adoptEpoch(epoch);
    if (!adopted.ok()) {
        return adopted;
    }

    RoomStatus persisted = persistAndInstall(std::move(candidate));
    if (!persisted.ok()) {
        return persisted;
    }

    leader_ = true;
    leaderRevision_ = leaderRevision;
    machine_->setLeader(true);
    return {};
}

void RoomActor::stepDown()
{
    leader_ = false;
    machine_->setLeader(false);
}

RoomStatus RoomActor::ensureMode(std::uint8_t syncStrictness)
{
    if (syncStrictness > 1) {
        return {RoomError::ModeMismatch, "syncStrictness 必须为 0 或 1"};
    }
    const RoomState& current = machine_->state();
    const bool isFollow = dynamic_cast<const FollowRoom*>(machine_.get()) != nullptr;
    const bool wantFollow = syncStrictness == 0;

    if (current.phase != Phase::Idle) {
        if (isFollow != wantFollow) {
            return {RoomError::ModeMismatch, "房间已锁定为另一条播放路径"};
        }
        return {};
    }
    if (isFollow == wantFollow) {
        return {};
    }
    if (!leader_) {
        return notLeader();
    }

    RoomState seeded = current;
    seeded.syncStrictness = syncStrictness;
    std::unique_ptr<IRoomMachine> next = makeMachine(roomId_, syncStrictness, dedupCapacity_);
    RoomStatus restored = next->restore(seeded, machine_->dedupEntries());
    if (!restored.ok()) {
        return restored;
    }
    next->seedMembers(machine_->members());
    next->setLeader(true);
    if (stopBarrierTimeoutUs_ != 0) {
        next->setStopBarrierTimeout(stopBarrierTimeoutUs_);
    }
    if (interRoundWindowUs_ != 0) {
        next->setInterRoundWindowUs(interRoundWindowUs_);
    }
    machine_ = std::move(next);
    return {};
}

void RoomActor::setStopBarrierTimeout(MonoUs timeoutUs) noexcept
{
    stopBarrierTimeoutUs_ = timeoutUs;
    if (machine_) {
        machine_->setStopBarrierTimeout(timeoutUs);
    }
}

void RoomActor::setInterRoundWindowUs(MonoUs intervalUs) noexcept
{
    interRoundWindowUs_ = intervalUs;
    if (machine_) {
        machine_->setInterRoundWindowUs(intervalUs);
    }
}

std::vector<Guid> RoomActor::takeReadyEvictedSessions() noexcept
{
    return machine_ ? machine_->takeReadyEvictedSessions() : std::vector<Guid>{};
}

std::vector<Guid> RoomActor::stopBarrierMissingSessions() const
{
    return machine_ ? machine_->stopBarrierMissingSessions() : std::vector<Guid>{};
}

bool RoomActor::replicaJoinAllowedInGap() const noexcept
{
    return machine_ ? machine_->replicaJoinAllowedInGap() : false;
}

bool RoomActor::isGapNewcomer(Guid sessionId) const noexcept
{
    return machine_ ? machine_->isGapNewcomer(sessionId) : false;
}

RoomStatus RoomActor::resetForHostDeparture()
{
    if (!leader_) {
        return {RoomError::NotLeader, {}};
    }
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus status = candidate->removeHost();
    if (!status.ok()) {
        return status;
    }
    return persistAndInstall(std::move(candidate));
}

RoomStatus RoomActor::resetRoom()
{
    if (!leader_) {
        return {RoomError::NotLeader, {}};
    }
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    candidate->resetRoom();
    // 重置的是房间业务状态，不是房间对象/leader 身份；下一位主播仍可进入。
    candidate->setLeader(true);
    return persistAndInstall(std::move(candidate));
}

RoomStatus RoomActor::addReplica(Guid sessionId)
{
    if (!leader_) {
        return notLeader();
    }
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus status = candidate->addReplica(sessionId);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(std::move(candidate));
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::removeReplica(Guid sessionId)
{
    if (!leader_) {
        return notLeader();
    }
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus status = candidate->removeReplica(sessionId, 0);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(std::move(candidate));
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::advancePlaylistIndex(std::uint32_t index)
{
    if (!leader_) {
        return notLeader();
    }
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus status = candidate->advancePlaylistIndex(index);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(std::move(candidate));
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::prepare(const protocol::Prepare& prepare)
{
    if (!leader_) {
        return notLeader();
    }
    RoomStatus mode = ensureMode(prepare.syncStrictness);
    if (!mode.ok()) {
        return mode;
    }
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus status = candidate->onPrepare(prepare);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(std::move(candidate));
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
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus status = candidate->onReady(ready);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(std::move(candidate));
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
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus status = candidate->onScheduled(scheduled);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(std::move(candidate));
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
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus status = candidate->onStopped(stopped, role, nowMonoUs);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(std::move(candidate));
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
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus status = candidate->onHostSnapshot(snapshot);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(std::move(candidate));
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::finishServerStop(MonoUs nowMonoUs)
{
    if (!leader_) {
        return notLeader();
    }
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus status = candidate->finishServerStop(nowMonoUs);
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(std::move(candidate));
    if (!status.ok()) {
        return status;
    }
    publishCommitted();
    return {};
}

RoomStatus RoomActor::rewindScheduledStart()
{
    if (!leader_) {
        return notLeader();
    }
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    RoomStatus status = candidate->rewindScheduledStart();
    if (!status.ok()) {
        return status;
    }
    status = persistAndInstall(std::move(candidate));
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
    outcome.epoch = machine_->state().epoch;
    outcome.playbackId = machine_->state().playbackId;
    if (!leader_) {
        outcome.error = RoomError::NotLeader;
        return outcome;
    }

    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    outcome = candidate->onHostCommand(command, nowMonoUs);
    if (outcome.result != protocol::CommitResult::Committed) {
        return outcome;
    }

    RoomStatus status = persistAndInstall(std::move(candidate));
    if (!status.ok()) {
        if (status.code == RoomError::StorageTimeout) {
            // 超时后已重新加载；若同 ID 已提交则返回原结果，否则让主播重试。
            std::unique_ptr<IRoomMachine> retryMachine = machine_->clone();
            HostCommandOutcome retried = retryMachine->onHostCommand(command, nowMonoUs);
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

    // 上一个/下一个由服务端下发新的 Prepare 完成换素材，不再向分播转发游标命令。
    if (command.command != protocol::CommandType::Previous &&
        command.command != protocol::CommandType::Next) {
        protocol::ControlEvent control;
        control.epoch = machine_->state().epoch;
        control.playbackId = machine_->state().playbackId;
        control.controlRev = outcome.controlRev;
        control.operationId = command.operationId;
        control.hostSeq = command.hostSeq;
        control.command = command.command;
        control.value = command.value;
        publishCommitted(&control);
        return outcome;
    }
    publishCommitted();
    return outcome;
}

RoomStatus RoomActor::pollTimeouts(MonoUs nowMonoUs)
{
    if (!leader_) {
        return {};
    }
    std::unique_ptr<IRoomMachine> candidate = machine_->clone();
    const RoomStatus status = candidate->pollTimeouts(nowMonoUs);
    // pollTimeouts 可能只推进内部状态（如轮间窗口到期 completeStop）而不返回 StopAborted，
    // 因此成功时必须安装候选状态，否则阶段会永久停在 Stopping。
    if (!status.ok() && status.code != RoomError::StopAborted) {
        return status;
    }
    RoomStatus persisted = persistAndInstall(std::move(candidate));
    if (!persisted.ok()) {
        return persisted;
    }
    publishCommitted();
    return status;
}

RoomStatus RoomActor::persistAndInstall(std::unique_ptr<IRoomMachine> candidate)
{
    std::vector<std::uint8_t> payload;
    if (!encodeRoomState(candidate->state(), candidate->dedupEntries(), payload)) {
        return {RoomError::StorageCorrupt, "状态快照编码失败"};
    }

    if (hasCommittedState_ && payload == lastPayload_) {
        machine_ = std::move(candidate);
        return {};
    }

    storage::RoomCasRequest request;
    request.roomId = roomId_;
    request.expectedRevision = revision_;
    request.epoch = candidate->state().epoch;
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
    publisher_.publishCommitted(machine_->state());
    for (const RoomEvent& event : machine_->events()) {
        publisher_.publishEvent(event);
    }
    machine_->clearEvents();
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

    const Epoch previousEpoch = machine_->state().epoch;
    machine_ = makeMachine(roomId_, state.syncStrictness, dedupCapacity_);
    RoomStatus restored = machine_->restore(state, dedup);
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
            machine_->setLeader(true);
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

} // namespace syncplayer::servercatalog
