#include "syncplayer/room/RoomStateMachine.h"

namespace syncplayer::room {
namespace {

std::uint8_t sessionBit(SessionId sessionId)
{
    return static_cast<std::uint8_t>(1u << sessionId);
}

} // namespace

RoomStateMachine::RoomStateMachine(RoomId roomId, std::size_t dedupCapacity)
    : dedupCapacity_(dedupCapacity == 0 ? 1 : dedupCapacity)
{
    state_.roomId = roomId;
}

RoomStatus RoomStateMachine::checkEpoch(Epoch epoch) const
{
    if (epoch == state_.epoch) {
        return {};
    }
    if (epoch < state_.epoch) {
        return {RoomError::StaleEpoch, "epoch 低于当前任期"};
    }
    return {RoomError::EpochMismatch, "epoch 高于当前任期，需先 adoptEpoch"};
}

RoomStatus RoomStateMachine::checkPlayback(PlaybackId playbackId) const
{
    if (playbackId == state_.playbackId) {
        return {};
    }
    return {RoomError::StalePlayback, "playbackId 与当前轮次不一致"};
}

RoomStatus RoomStateMachine::adoptEpoch(Epoch epoch)
{
    if (epoch <= state_.epoch) {
        return {RoomError::StaleEpoch, "epoch 必须严格递增"};
    }
    state_.epoch = epoch;
    return {};
}

void RoomStateMachine::setStopBarrierTimeout(MonoUs timeoutUs) noexcept
{
    stopTimeoutUs_ = timeoutUs;
}

RoomStatus RoomStateMachine::restore(const RoomState& state,
                                     const std::deque<DedupEntry>& dedup)
{
    if (state.roomId != state_.roomId) {
        return {RoomError::StorageCorrupt, "快照 roomId 与 actor 不一致"};
    }
    switch (state.phase) {
    case Phase::Idle:
    case Phase::Preparing:
    case Phase::Scheduled:
    case Phase::Playing:
    case Phase::Paused:
    case Phase::Stopping:
        break;
    default:
        return {RoomError::StorageCorrupt, "快照 phase 非法"};
    }
    if (state.volume > protocol::kMaxVolume) {
        return {RoomError::StorageCorrupt, "快照 volume 超过 100"};
    }

    state_ = state;
    state_.readyMask = static_cast<std::uint8_t>(state_.readyMask & state_.expectedMask);
    state_.stoppedMask = static_cast<std::uint8_t>(state_.stoppedMask & state_.expectedMask);
    memberMask_ = state_.expectedMask;

    dedup_.clear();
    for (const DedupEntry& entry : dedup) {
        dedup_.push_back(entry);
    }
    while (dedup_.size() > dedupCapacity_) {
        dedup_.pop_front();
    }

    leader_ = false;
    events_.clear();
    readyBarrier_.clear();
    stopBarrier_.clear();
    stopDeadlineMonoUs_ = 0;
    stopTimeoutArmed_ = false;
    allReadyEmitted_ = false;
    hostGone_ = false;
    hostStopReceived_ = false;
    hostStopExpected_ = false;

    if (state.phase == Phase::Preparing) {
        readyBarrier_.restore(state.epoch, state.playbackId, state.expectedMask,
                              state.readyMask);
        allReadyEmitted_ = readyBarrier_.satisfied();
    } else if (state.phase == Phase::Stopping) {
        stopBarrier_.restore(state.epoch, state.playbackId, state.expectedMask,
                             state.stoppedMask);
        // 崩溃恢复时无法得知 Host 是否仍在，Follow 下保守地继续要求 Host EOF；
        // 若 Host 已离开，屏障会在超时后中止并回到 Idle。
        hostStopExpected_ = state.syncStrictness == 0;
    } else if (state.phase == Phase::Scheduled || state.phase == Phase::Playing ||
               state.phase == Phase::Paused) {
        readyBarrier_.restore(state.epoch, state.playbackId, state.expectedMask,
                              state.readyMask);
        allReadyEmitted_ = true;
    }
    return {};
}

void RoomStateMachine::rearmStopTimeout(MonoUs nowMonoUs) noexcept
{
    if (state_.phase != Phase::Stopping) {
        return;
    }
    stopDeadlineMonoUs_ = nowMonoUs + stopTimeoutUs_;
    stopTimeoutArmed_ = true;
}

RoomStatus RoomStateMachine::addReplica(SessionId sessionId)
{
    if (sessionId > protocol::kMaxReplicaSessionId) {
        return {RoomError::SessionInvalid, "sessionId 必须在 0..7"};
    }
    const std::uint8_t bit = sessionBit(sessionId);
    if ((memberMask_ & bit) != 0) {
        return {};
    }

    // Follow 模式：Playing/Paused/Scheduled/Stopping 阶段禁止中途加入。
    // 一旦素材对齐起播，就不允许新分播加入，保证所有人从头到尾完整体验。
    // Sync-Lock 模式照旧允许 late join + 快照恢复。
    if (state_.syncStrictness == 0) {
        switch (state_.phase) {
        case Phase::Idle:
        case Phase::Preparing:
            break;  // 这两个阶段允许加入
        default:
            return {RoomError::InvalidPhase,
                    "Follow 模式禁止播放中途加入，请在 Prepare 阶段前加入"};
        }
    }

    memberMask_ = static_cast<std::uint8_t>(memberMask_ | bit);

    if (state_.phase != Phase::Preparing) {
        // Scheduled/Playing/Paused/Stopping 的 late join 通过快照恢复，不倒填掩码。
        return {};
    }

    state_.expectedMask = static_cast<std::uint8_t>(state_.expectedMask | bit);
    readyBarrier_.setExpectedMask(state_.expectedMask);
    state_.readyMask = readyBarrier_.receivedMask();

    if (!readyBarrier_.satisfied()) {
        allReadyEmitted_ = false;
        return {};
    }
    if (!allReadyEmitted_) {
        allReadyEmitted_ = true;
        emitEvent(RoomEventType::AllReady, readyBarrier_.receivedMask(), StopReason::Normal);
    }
    return {};
}

RoomStatus RoomStateMachine::removeReplica(SessionId sessionId, MonoUs nowMonoUs)
{
    if (sessionId > protocol::kMaxReplicaSessionId) {
        return {RoomError::SessionInvalid, "sessionId 必须在 0..7"};
    }
    const std::uint8_t bit = sessionBit(sessionId);
    memberMask_ = static_cast<std::uint8_t>(memberMask_ & static_cast<std::uint8_t>(~bit));

    if (state_.phase == Phase::Stopping) {
        stopBarrier_.revoke(sessionId);
        state_.expectedMask = stopBarrier_.expectedMask();
        state_.stoppedMask = stopBarrier_.receivedMask();
        if (stopBarrierSatisfied()) {
            completeStop(StopReason::Normal, false);
        }
        return {};
    }

    readyBarrier_.revoke(sessionId);
    state_.expectedMask = readyBarrier_.expectedMask();
    state_.readyMask = readyBarrier_.receivedMask();

    if (state_.phase == Phase::Preparing && readyBarrier_.satisfied() &&
        !allReadyEmitted_) {
        allReadyEmitted_ = true;
        emitEvent(RoomEventType::AllReady, readyBarrier_.receivedMask(), StopReason::Normal);
    }

    // Follow 模式边界条件: Playing/Scheduled/Paused 阶段分播掉线 → 立即自动 beginStop
    // 因为 Follow 全自动 EOF，有人掉线就应该开始 Stop 屏障等剩余人 EOF
    if (state_.syncStrictness == 0 &&
        (state_.phase == Phase::Playing || state_.phase == Phase::Paused ||
         state_.phase == Phase::Scheduled)) {
        beginStop(nowMonoUs);
    }

    return {};
}

RoomStatus RoomStateMachine::removeHost()
{
    // memberMask_ 只记录分播（Host 不在其中），这里不能改动它，
    // 否则 sessionId=0 的分播位会被误清。
    hostGone_ = true;
    hostStopExpected_ = false;

    if (state_.phase == Phase::Stopping) {
        // Host 已离开，不再等待其 EOF。
        state_.stoppedMask = stopBarrier_.receivedMask();
        if (stopBarrierSatisfied()) {
            completeStop(StopReason::Normal, false);
        }
        return {};
    }

    // 注意：Host 掉线的 Follow StopAll 动作由上层 RoomPlaybackService::removeHost
    // 通过 HostCommand(Stop) 统一触发。这里只做掩码清理，不触发状态机转换。
    // KeepPlaying (hostDisconnectAction=1) 也由上层配置决定。

    return {};
}

void RoomStateMachine::resetRoom()
{
    state_ = RoomState{};
    memberMask_ = 0;
    readyBarrier_.reset(0, 0, 0);
    stopBarrier_.reset(0, 0, 0);
    stopDeadlineMonoUs_ = 0;
    stopTimeoutArmed_ = false;
    allReadyEmitted_ = false;
    hostGone_ = false;
    hostStopExpected_ = false;
    hostStopReceived_ = false;
}

RoomStatus RoomStateMachine::onPrepare(const protocol::Prepare& prepare)
{
    if (!leader_) {
        return {RoomError::NotLeader, "节点不是 leader"};
    }
    RoomStatus status = checkEpoch(prepare.epoch);
    if (!status.ok()) {
        return status;
    }
    if (state_.phase != Phase::Idle) {
        return {RoomError::InvalidPhase, "Prepare 仅允许在 Idle"};
    }
    if (prepare.playbackId == 0 || prepare.playbackId <= state_.playbackId) {
        return {RoomError::StalePlayback, "playbackId 必须大于当前轮次"};
    }

    state_.playbackId = prepare.playbackId;
    state_.materialId = prepare.materialId;
    state_.materialHash = prepare.materialHash;
    state_.lightingHash = prepare.lightingHash;
    state_.lightingId = prepare.lightingId;
    state_.lightingSizeBytes = prepare.lightingSizeBytes;
    state_.playlistRevision = prepare.playlistRevision;
    state_.phase = Phase::Preparing;
    state_.expectedMask = prepare.expectedMask;
    state_.readyMask = 0;
    state_.stoppedMask = 0;
    state_.syncStrictness = prepare.syncStrictness;
    state_.startPositionUs = prepare.startPositionUs;
    state_.startAtHostMonoUs = 0;
    state_.positionUs = prepare.startPositionUs;
    state_.playing = false;

    readyBarrier_.reset(state_.epoch, state_.playbackId, prepare.expectedMask);
    stopBarrier_.clear();
    stopDeadlineMonoUs_ = 0;
    stopTimeoutArmed_ = false;
    allReadyEmitted_ = false;
    hostGone_ = false;
    hostStopExpected_ = false;
    hostStopReceived_ = false;

    if (readyBarrier_.satisfied()) {
        allReadyEmitted_ = true;
        emitEvent(RoomEventType::AllReady, 0, StopReason::Normal);
    }
    return {};
}

RoomStatus RoomStateMachine::onReady(const protocol::Ready& ready)
{
    if (!leader_) {
        return {RoomError::NotLeader, "节点不是 leader"};
    }
    RoomStatus status = checkEpoch(ready.epoch);
    if (!status.ok()) {
        return status;
    }
    status = checkPlayback(ready.playbackId);
    if (!status.ok()) {
        return status;
    }
    if (state_.phase != Phase::Preparing) {
        return {RoomError::InvalidPhase, "Ready 仅允许在 Preparing"};
    }

    const SessionId sessionId = ready.auth.sessionId;
    if (!readyBarrier_.isExpected(sessionId)) {
        return {RoomError::SessionNotExpected, "会话不在 Ready 屏障中"};
    }

    if (!ready.ready) {
        readyBarrier_.clearReceived(sessionId);
        state_.readyMask = readyBarrier_.receivedMask();
        return {};
    }
    if (ready.materialHash != state_.materialHash) {
        return {RoomError::MaterialMismatch, "Ready 素材哈希与 Prepare 不一致"};
    }
    // 灯光：仅在双方都提供了哈希/标识时才校验；空值视为未启用（兼容旧客户端）。
    if (!ready.lightingHash.empty() && !state_.lightingHash.empty() &&
        ready.lightingHash != state_.lightingHash) {
        return {RoomError::LightingMismatch, "Ready 灯光哈希与 Prepare 不一致"};
    }
    if (!ready.lightingId.empty() && !state_.lightingId.empty() &&
        ready.lightingId != state_.lightingId) {
        return {RoomError::LightingMismatch, "Ready 灯光标识与 Prepare 不一致"};
    }

    status = readyBarrier_.acknowledge(sessionId, ready.epoch, ready.playbackId);
    if (!status.ok()) {
        return status;
    }
    state_.readyMask = readyBarrier_.receivedMask();

    if (readyBarrier_.satisfied() && !allReadyEmitted_) {
        allReadyEmitted_ = true;
        emitEvent(RoomEventType::AllReady, readyBarrier_.receivedMask(), StopReason::Normal);
    }
    return {};
}

RoomStatus RoomStateMachine::onScheduled(const protocol::Scheduled& scheduled)
{
    if (!leader_) {
        return {RoomError::NotLeader, "节点不是 leader"};
    }
    RoomStatus status = checkEpoch(scheduled.epoch);
    if (!status.ok()) {
        return status;
    }
    status = checkPlayback(scheduled.playbackId);
    if (!status.ok()) {
        return status;
    }
    if (state_.phase != Phase::Preparing) {
        return {RoomError::InvalidPhase, "Scheduled 仅允许在 Preparing"};
    }
    if (!readyBarrier_.satisfied()) {
        return {RoomError::BarrierIncomplete, "Ready 未收齐，禁止起播"};
    }
    if (scheduled.startAtHostMonoUs == 0) {
        return {RoomError::InvalidCommand, "缺少 startAtHostMonoUs"};
    }

    state_.phase = Phase::Scheduled;
    state_.startAtHostMonoUs = scheduled.startAtHostMonoUs;
    state_.startPositionUs = scheduled.startPositionUs;
    state_.positionUs = scheduled.startPositionUs;
    state_.playing = false;
    return {};
}

RoomStatus RoomStateMachine::onStopped(const protocol::Stopped& stopped,
                                       protocol::Role role,
                                       MonoUs nowMonoUs)
{
    if (!leader_) {
        return {RoomError::NotLeader, "节点不是 leader"};
    }
    RoomStatus status = checkEpoch(stopped.epoch);
    if (!status.ok()) {
        return status;
    }
    status = checkPlayback(stopped.playbackId);
    if (!status.ok()) {
        return status;
    }

    const bool fromHost = role == protocol::Role::Host;

    // Follow 模式自动 EOF：第一个 Stopped 到来时 phase 还是 Playing/Paused/Scheduled
    // 则自动 beginStop，不需要 Host 发 HostCommand(Stop)。
    if (state_.syncStrictness == 0 && state_.phase != Phase::Stopping) {
        if (state_.phase != Phase::Playing && state_.phase != Phase::Paused &&
            state_.phase != Phase::Scheduled) {
            return {RoomError::InvalidPhase, "Follow 模式 Stopped 仅允许在 Playing/Paused/Scheduled"};
        }
        beginStop(nowMonoUs);
    }

    if (state_.phase != Phase::Stopping) {
        return {RoomError::InvalidPhase, "Stopped 仅允许在 Stopping"};
    }

    if (!fromHost) {
        const SessionId sessionId = stopped.auth.sessionId;
        if (!stopBarrier_.isExpected(sessionId)) {
            return {RoomError::SessionNotExpected, "会话不在 Stopped 屏障中"};
        }
        if (stopped.reason != StopReason::Normal) {
            completeStop(stopped.reason, true);
            return {};
        }
        status = stopBarrier_.acknowledge(sessionId, stopped.epoch, stopped.playbackId);
        if (!status.ok()) {
            return status;
        }
        state_.stoppedMask = stopBarrier_.receivedMask();
    } else if (stopped.reason != StopReason::Normal) {
        completeStop(stopped.reason, true);
        return {};
    } else {
        // Host 的 EOF 用独立布尔记录，不占用分播位（Host 与 Replica#0 的 sessionId 都是 0）。
        hostStopReceived_ = true;
    }

    if (stopBarrierSatisfied()) {
        completeStop(StopReason::Normal, false);
    }
    return {};
}

RoomStatus RoomStateMachine::onHostSnapshot(const protocol::HostPlaybackSnapshot& snapshot)
{
    if (!leader_) {
        return {RoomError::NotLeader, "节点不是 leader"};
    }
    RoomStatus status = checkEpoch(snapshot.epoch);
    if (!status.ok()) {
        return status;
    }
    status = checkPlayback(snapshot.playbackId);
    if (!status.ok()) {
        return status;
    }
    if (snapshot.controlRev < state_.controlRev) {
        return {RoomError::StaleControlRev, "快照 controlRev 低于已提交修订"};
    }
    if (state_.phase != Phase::Scheduled && state_.phase != Phase::Playing &&
        state_.phase != Phase::Paused) {
        return {RoomError::InvalidPhase, "快照仅允许在 Scheduled/Playing/Paused"};
    }
    if (snapshot.volume > protocol::kMaxVolume) {
        return {RoomError::InvalidCommand, "volume 超过 100"};
    }

    state_.controlRev = snapshot.controlRev;
    state_.positionUs = snapshot.positionUs;
    state_.volume = snapshot.volume;
    state_.muted = snapshot.muted;
    state_.playing = snapshot.playing;

    if (snapshot.playing &&
        (state_.phase == Phase::Scheduled || state_.phase == Phase::Paused)) {
        state_.phase = Phase::Playing;
    } else if (!snapshot.playing && state_.phase == Phase::Playing) {
        state_.phase = Phase::Paused;
    }
    return {};
}

HostCommandOutcome RoomStateMachine::onHostCommand(const protocol::HostCommand& command,
                                                   MonoUs nowMonoUs)
{
    HostCommandOutcome outcome;
    outcome.epoch = state_.epoch;
    outcome.playbackId = state_.playbackId;

    if (!leader_) {
        outcome.error = RoomError::NotLeader;
        return outcome;
    }
    if (command.operationId == 0 || command.hostSeq == 0) {
        outcome.error = RoomError::InvalidCommand;
        return outcome;
    }
    if (command.auth.roomId != state_.roomId ||
        command.auth.role != protocol::Role::Host) {
        outcome.error = RoomError::InvalidCommand;
        return outcome;
    }

    // 去重先于任期校验：新 leader 上重试旧 operationId 也必须返回原结果。
    if (const DedupEntry* entry = findDedup(command.operationId)) {
        if (samePayload(*entry, command)) {
            outcome.result = CommitResult::DuplicateCommitted;
            outcome.controlRev = entry->controlRev;
            outcome.epoch = entry->epoch;
            outcome.playbackId = entry->playbackId;
            return outcome;
        }
        outcome.error = RoomError::DuplicatePayloadConflict;
        return outcome;
    }

    RoomStatus status = checkEpoch(command.epoch);
    if (!status.ok()) {
        outcome.error = status.code;
        return outcome;
    }
    status = checkPlayback(command.playbackId);
    if (!status.ok()) {
        outcome.error = status.code;
        return outcome;
    }
    if (command.hostSeq <= state_.maxHostSeq) {
        outcome.error = RoomError::StaleHostSeq;
        return outcome;
    }
    if (!commandValueValid(command)) {
        outcome.error = RoomError::InvalidCommand;
        return outcome;
    }

    // Stop 幂等：如果已经在 Stopping 阶段，跳过 applyCommand（beginStop 已被 removeReplica/removeHost 触发）
    if (command.command == protocol::CommandType::Stop && state_.phase == Phase::Stopping) {
        outcome.result = CommitResult::Committed;
        outcome.controlRev = state_.controlRev;
        return outcome;
    }

    if (!phaseAccepts(command.command)) {
        outcome.error = RoomError::InvalidPhase;
        return outcome;
    }

    applyCommand(command, nowMonoUs);
    ++state_.controlRev;
    state_.maxHostSeq = command.hostSeq;
    remember(command);

    outcome.result = CommitResult::Committed;
    outcome.controlRev = state_.controlRev;
    outcome.epoch = state_.epoch;
    outcome.playbackId = state_.playbackId;
    outcome.error = RoomError::Ok;
    return outcome;
}

RoomStatus RoomStateMachine::pollTimeouts(MonoUs nowMonoUs)
{
    if (state_.phase != Phase::Stopping) {
        return {};
    }
    if (!stopTimeoutArmed_) {
        return {};
    }
    if (stopBarrierSatisfied()) {
        return {};
    }
    if (nowMonoUs < stopDeadlineMonoUs_) {
        return {};
    }
    completeStop(StopReason::Aborted, true);
    return {RoomError::StopAborted, "Stopped 屏障超时"};
}

bool RoomStateMachine::stopBarrierSatisfied() const noexcept
{
    return stopBarrier_.satisfied() && (!hostStopExpected_ || hostStopReceived_);
}

bool RoomStateMachine::phaseAccepts(CommandType command) const
{
    const Phase phase = state_.phase;
    switch (command) {
    case CommandType::Play:
    case CommandType::Pause:
    case CommandType::Stop:
    case CommandType::Seek:
        return phase == Phase::Scheduled || phase == Phase::Playing ||
               phase == Phase::Paused;
    case CommandType::Previous:
    case CommandType::Next:
    case CommandType::Mute:
    case CommandType::Volume:
        return phase == Phase::Preparing || phase == Phase::Scheduled ||
               phase == Phase::Playing || phase == Phase::Paused;
    default:
        return false;
    }
}

bool RoomStateMachine::commandValueValid(const protocol::HostCommand& command) const
{
    switch (command.command) {
    case CommandType::Volume:
        return command.value <= protocol::kMaxVolume;
    case CommandType::Mute:
        return command.value <= 1;
    case CommandType::Previous:
    case CommandType::Next:
    case CommandType::Play:
    case CommandType::Pause:
    case CommandType::Stop:
    case CommandType::Seek:
        return true;
    default:
        return false;
    }
}

void RoomStateMachine::applyCommand(const protocol::HostCommand& command, MonoUs nowMonoUs)
{
    switch (command.command) {
    case CommandType::Play:
        state_.phase = Phase::Playing;
        state_.playing = true;
        break;
    case CommandType::Pause:
        state_.phase = Phase::Paused;
        state_.playing = false;
        break;
    case CommandType::Stop:
        beginStop(nowMonoUs);
        break;
    case CommandType::Seek:
        state_.positionUs = command.value;
        break;
    case CommandType::Mute:
        state_.muted = command.value != 0;
        break;
    case CommandType::Volume:
        state_.volume = static_cast<std::uint8_t>(command.value);
        break;
    case CommandType::Previous:
    case CommandType::Next:
        break;
    default:
        break;
    }
}

void RoomStateMachine::beginStop(MonoUs nowMonoUs)
{
    // 幂等保护：可能被 Follow removeReplica 自动 beginStop 和 HostCommand(Stop) 重复触发
    if (state_.phase == Phase::Stopping) {
        return;
    }

    state_.phase = Phase::Stopping;
    state_.playing = false;
    state_.stoppedMask = 0;

    // Stop 屏障只统计分播位；Follow 模式下 Host 的 EOF 由独立布尔要求，
    // 因为 Host 与 Replica#0 的 sessionId 都是 0，不能靠掩码区分。
    stopBarrier_.reset(state_.epoch, state_.playbackId, state_.expectedMask);
    hostStopExpected_ = state_.syncStrictness == 0 && !hostGone_;
    hostStopReceived_ = false;

    stopDeadlineMonoUs_ = nowMonoUs + stopTimeoutUs_;
    stopTimeoutArmed_ = true;

    if (stopBarrierSatisfied()) {
        completeStop(StopReason::Normal, false);
    }
}

void RoomStateMachine::completeStop(StopReason reason, bool aborted)
{
    const std::uint8_t mask = stopBarrier_.receivedMask();
    state_.phase = Phase::Idle;
    state_.playing = false;
    state_.expectedMask = 0;
    state_.readyMask = 0;
    state_.stoppedMask = 0;
    state_.startAtHostMonoUs = 0;

    readyBarrier_.clear();
    stopBarrier_.clear();
    stopDeadlineMonoUs_ = 0;
    stopTimeoutArmed_ = false;
    allReadyEmitted_ = false;
    hostStopExpected_ = false;
    hostStopReceived_ = false;

    emitEvent(aborted ? RoomEventType::StopAborted : RoomEventType::StopCompleted, mask, reason);
}

void RoomStateMachine::emitEvent(RoomEventType type, std::uint8_t mask, StopReason reason)
{
    events_.push_back(RoomEvent{type, state_.epoch, state_.playbackId, mask, reason});
}

const DedupEntry* RoomStateMachine::findDedup(OperationId operationId) const
{
    for (const DedupEntry& entry : dedup_) {
        if (entry.operationId == operationId) {
            return &entry;
        }
    }
    return nullptr;
}

bool RoomStateMachine::samePayload(const DedupEntry& entry,
                                   const protocol::HostCommand& command) const
{
    return entry.epoch == command.epoch && entry.playbackId == command.playbackId &&
           entry.hostSeq == command.hostSeq && entry.command == command.command &&
           entry.value == command.value;
}

void RoomStateMachine::remember(const protocol::HostCommand& command)
{
    DedupEntry entry;
    entry.operationId = command.operationId;
    entry.hostSeq = command.hostSeq;
    entry.epoch = command.epoch;
    entry.playbackId = command.playbackId;
    entry.command = command.command;
    entry.value = command.value;
    entry.result = CommitResult::Committed;
    entry.controlRev = state_.controlRev;
    dedup_.push_back(entry);

    while (dedup_.size() > dedupCapacity_) {
        dedup_.pop_front();
    }
}

} // namespace syncplayer::room
