#include "syncplayer/servercatalog/FollowRoom.h"

#include <algorithm>
#include <memory>
#include <set>

namespace syncplayer::servercatalog {
namespace {

std::vector<Guid> toVector(const std::set<Guid>& values)
{
    return std::vector<Guid>(values.begin(), values.end());
}

bool validSession(Guid sessionId) noexcept
{
    return !protocol::isNullGuid(sessionId);
}

} // namespace

FollowRoom::FollowRoom(RoomId roomId, std::size_t dedupCapacity)
    : dedupCapacity_(dedupCapacity == 0 ? 1 : dedupCapacity)
{
    state_.roomId = roomId;
    state_.syncStrictness = 0;
}

std::unique_ptr<IRoomMachine> FollowRoom::clone() const
{
    return std::make_unique<FollowRoom>(*this);
}

RoomStatus FollowRoom::checkEpoch(Epoch epoch) const
{
    if (epoch == state_.epoch) {
        return {};
    }
    if (epoch < state_.epoch) {
        return {RoomError::StaleEpoch, "epoch 低于当前任期"};
    }
    return {RoomError::EpochMismatch, "epoch 高于当前任期，需先 adoptEpoch"};
}

RoomStatus FollowRoom::checkPlayback(PlaybackId playbackId) const
{
    if (playbackId == state_.playbackId) {
        return {};
    }
    return {RoomError::StalePlayback, "playbackId 与当前轮次不一致"};
}

RoomStatus FollowRoom::adoptEpoch(Epoch epoch)
{
    if (epoch <= state_.epoch) {
        return {RoomError::StaleEpoch, "epoch 必须严格递增"};
    }
    state_.epoch = epoch;
    return {};
}

void FollowRoom::setStopBarrierTimeout(MonoUs timeoutUs) noexcept
{
    stopTimeoutUs_ = timeoutUs;
}

void FollowRoom::setInterRoundWindowUs(MonoUs intervalUs) noexcept
{
    interRoundWindowUs_ = intervalUs;
}

std::vector<Guid> FollowRoom::takeReadyEvictedSessions() noexcept
{
    std::vector<Guid> sessions = std::move(readyEvictedSessions_);
    readyEvictedSessions_.clear();
    return sessions;
}

RoomStatus FollowRoom::restore(const RoomState& state,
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
    // v5.6：恢复时把 ready/stopped 裁剪到 expected 内，并据 expected 重建成员集合。
    auto clip = [](std::vector<Guid>& list, const std::vector<Guid>& expected) {
        std::vector<Guid> kept;
        for (const Guid sessionId : list) {
            if (std::find(expected.begin(), expected.end(), sessionId) != expected.end()) {
                kept.push_back(sessionId);
            }
        }
        std::sort(kept.begin(), kept.end());
        kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
        list = std::move(kept);
    };
    clip(state_.readySessions, state_.expectedSessions);
    clip(state_.stoppedSessions, state_.expectedSessions);
    members_.clear();
    members_.insert(state_.expectedSessions.begin(), state_.expectedSessions.end());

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
    interRoundDeadlineMonoUs_ = 0;
    interRoundArmed_ = false;
    stopAbortedPending_ = false;
    allReadyEmitted_ = false;
    readyEvictedSessions_.clear();
    hostGone_ = false;
    hostStopReceived_ = false;
    hostStopExpected_ = false;

    if (state.phase == Phase::Preparing) {
        readyBarrier_.restore(state.epoch, state.playbackId, state.expectedSessions,
                              state.readySessions);
        allReadyEmitted_ = readyBarrier_.satisfied();
    } else if (state.phase == Phase::Stopping) {
        stopBarrier_.restore(state.epoch, state.playbackId, state.expectedSessions,
                             state.stoppedSessions);
        // 崩溃恢复时无法得知 Host 是否仍在，Follow 下保守地继续要求 Host EOF；
        // 若 Host 已离开，屏障会在超时后中止并回到 Idle。
        hostStopExpected_ = true;
    } else if (state.phase == Phase::Scheduled || state.phase == Phase::Playing ||
               state.phase == Phase::Paused) {
        readyBarrier_.restore(state.epoch, state.playbackId, state.expectedSessions,
                              state.readySessions);
        allReadyEmitted_ = true;
    }
    return {};
}

void FollowRoom::rearmStopTimeout(MonoUs nowMonoUs) noexcept
{
    if (state_.phase != Phase::Stopping) {
        return;
    }
    stopDeadlineMonoUs_ = nowMonoUs + stopTimeoutUs_;
    stopTimeoutArmed_ = true;
}

RoomStatus FollowRoom::addReplica(Guid sessionId)
{
    if (!validSession(sessionId)) {
        return {RoomError::SessionInvalid, "sessionId 必须在 1..254"};
    }
    if (!members_.insert(sessionId).second) {
        return {};
    }

    // Follow：首窗内允许加入（含 Preparing，由 Catalog 用首窗把关）；
    // 无窗口时只允许 Idle 或 Stopping 且 Host 已 EOF 的轮间间隙。
    switch (state_.phase) {
    case Phase::Idle:
    case Phase::Preparing:
        break;
    case Phase::Stopping:
        if (!hostStopReceived_) {
            return {RoomError::InvalidPhase, "主播未结束本轮，禁止加入"};
        }
        // R-33：轮间窗口加入的新人只登记成员，不参与本轮停播/播放完回执。
        gapNewcomers_.insert(sessionId);
        break;
    default:
        return {RoomError::InvalidPhase,
                "Follow 仅在无进行中轮次时允许加入"};
    }

    // v5.6：成员集合已在函数开头插入，屏障期望随成员重建。

    if (state_.phase != Phase::Preparing) {
        // 轮间间隙加入：只记成员，绝不改动本轮屏障，避免拖住主播切换。
        return {};
    }

    state_.expectedSessions = toVector(members_);
    readyBarrier_.setExpectedSessions(state_.expectedSessions);
    state_.readySessions = readyBarrier_.receivedSessions();

    if (!readyBarrier_.satisfied() || !state_.hostReady) {
        allReadyEmitted_ = false;
        readyEvictedSessions_.clear();
        return {};
    }
    if (!allReadyEmitted_) {
        allReadyEmitted_ = true;
        emitEvent(RoomEventType::AllReady, readyBarrier_.receivedSessions(), StopReason::Normal);
    }
    return {};
}

RoomStatus FollowRoom::removeReplica(Guid sessionId, MonoUs nowMonoUs)
{
    if (!validSession(sessionId)) {
        return {RoomError::SessionInvalid, "sessionId 必须在 1..254"};
    }
    members_.erase(sessionId);
    // R-33：离开即不再保留新人标识；成员集合与屏障同步收缩。
    gapNewcomers_.erase(sessionId);

    if (state_.phase == Phase::Stopping) {
        stopBarrier_.revoke(sessionId);
        state_.expectedSessions = stopBarrier_.expectedSessions();
        state_.stoppedSessions = stopBarrier_.receivedSessions();
        markStopSatisfied(nowMonoUs);
        return {};
    }

    readyBarrier_.revoke(sessionId);
    state_.expectedSessions = readyBarrier_.expectedSessions();
    state_.readySessions = readyBarrier_.receivedSessions();

    if (state_.phase == Phase::Preparing && readyBarrier_.satisfied() &&
        !allReadyEmitted_) {
        allReadyEmitted_ = true;
        emitEvent(RoomEventType::AllReady, readyBarrier_.receivedSessions(), StopReason::Normal);
    }

    // Follow 全自动 EOF：Playing/Scheduled/Paused 阶段分播掉线 → 立即 beginStop。
    if (state_.phase == Phase::Playing || state_.phase == Phase::Paused ||
        state_.phase == Phase::Scheduled) {
        beginStop(nowMonoUs);
    }

    return {};
}

RoomStatus FollowRoom::removeHost()
{
    // v5.6：成员集合只记录分播；Host 不在其中，这里不改动它。
    hostGone_ = true;
    hostStopExpected_ = false;

    if (state_.phase == Phase::Stopping) {
        // Host 已离开，不再等待其 EOF；轮间窗口从下一次 tick 起算。
        state_.stoppedSessions = stopBarrier_.receivedSessions();
        markStopSatisfied(0);
        return {};
    }

    // 注意：Host 掉线的 Follow StopAll 动作由上层 RoomPlaybackService::removeHost
    // 通过 HostCommand(Stop) 统一触发。这里只做掩码清理，不触发状态机转换。
    // KeepPlaying (hostDisconnectAction=1) 也由上层配置决定。

    return {};
}

void FollowRoom::resetRoom()
{
    state_ = RoomState{};
    members_.clear();
    readyBarrier_.reset(0, 0, {});
    stopBarrier_.reset(0, 0, {});
    stopDeadlineMonoUs_ = 0;
    stopTimeoutArmed_ = false;
    interRoundDeadlineMonoUs_ = 0;
    interRoundArmed_ = false;
    stopAbortedPending_ = false;
    allReadyEmitted_ = false;
    readyEvictedSessions_.clear();
    // R-33：空房复位后不保留轮间新人标识。
    gapNewcomers_.clear();
    hostGone_ = false;
    hostStopExpected_ = false;
    hostStopReceived_ = false;
}

RoomStatus FollowRoom::advancePlaylistIndex(std::uint32_t index)
{
    // 指针前移的唯一触发点在编排层“收到主播播完回执”处；这里只写索引，
    // 不改阶段、不碰屏障与计时，也不做预推或回退。
    state_.playlistIndex = index;
    return {};
}

RoomStatus FollowRoom::onPrepare(const protocol::Prepare& prepare)
{
    if (!leader_) {
        return {RoomError::NotLeader, "节点不是 leader"};
    }
    RoomStatus status = checkEpoch(prepare.epoch);
    if (!status.ok()) {
        return status;
    }
    // Follow：只要还没起播就可以换素材；Preparing、已排定、轮间窗口均放行，
    // 切完重新下发并重新收齐回执（R-29）。只有已起播（播放/暂停）才拒绝。
    if (state_.phase == Phase::Playing || state_.phase == Phase::Paused) {
        return {RoomError::InvalidPhase, "播放中禁止切素材"};
    }
    if (prepare.syncStrictness != 0) {
        return {RoomError::ModeMismatch, "FollowRoom 只接受 syncStrictness=0"};
    }
    if (prepare.playbackId == 0 || prepare.playbackId <= state_.playbackId) {
        return {RoomError::StalePlayback, "playbackId 必须大于当前轮次"};
    }

    state_.playbackId = prepare.playbackId;
    state_.materialId = prepare.materialId;
    state_.materialHash = prepare.materialHash;
    state_.playlistRevision = prepare.playlistRevision;
    // 指针前移唯一触发点：主播播完当前素材的回执到达后，编排层才下发下一项，
    // 这里随该轮 Prepare 写入索引；其余时刻不预推、不回退。
    state_.playlistIndex = prepare.playlistIndex;
    state_.phase = Phase::Preparing;
    state_.expectedSessions = toVector(members_);
    state_.readySessions.clear();
    state_.stoppedSessions.clear();
    state_.syncStrictness = 0;
    state_.hostReady = false;
    state_.startPositionUs = prepare.startPositionUs;
    state_.startAtHostMonoUs = 0;
    state_.positionUs = prepare.startPositionUs;
    state_.playing = false;

    readyBarrier_.reset(state_.epoch, state_.playbackId, state_.expectedSessions);
    stopBarrier_.clear();
    stopDeadlineMonoUs_ = 0;
    stopTimeoutArmed_ = false;
    interRoundDeadlineMonoUs_ = 0;
    interRoundArmed_ = false;
    stopAbortedPending_ = false;
    allReadyEmitted_ = false;
    readyEvictedSessions_.clear();
    hostGone_ = false;
    hostStopExpected_ = false;
    hostStopReceived_ = false;
    // R-33：新 Prepare 即进入下一轮，轮间加入者转为普通成员。
    gapNewcomers_.clear();

    if (readyBarrier_.satisfied()) {
        allReadyEmitted_ = true;
        emitEvent(RoomEventType::AllReady, {}, StopReason::Normal);
    }
    return {};
}

RoomStatus FollowRoom::onReady(const protocol::Ready& ready)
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

    // Host 也发 Ready，但不占 Ready 掩码位（Host 与 Replica#0 的 sessionId 都是 0）。
    if (ready.auth.role == protocol::Role::Host) {
        if (ready.materialHash != state_.materialHash) {
            return {RoomError::MaterialMismatch, "Ready 素材哈希与 Prepare 不一致"};
        }
        state_.hostReady = ready.ready;
        if (state_.hostReady) {
            // Follow 以 Ready 屏障为准（第35章）：主播就绪后继续等尚未 Ready 的分播，
            // 不因未 Ready 剔除成员或请出房间；未齐时 AllReady 不触发、不起播。
            state_.readySessions = readyBarrier_.receivedSessions();
            state_.expectedSessions = readyBarrier_.expectedSessions();
        }
        if (state_.hostReady && readyBarrier_.satisfied() && !allReadyEmitted_) {
            allReadyEmitted_ = true;
            emitEvent(RoomEventType::AllReady, readyBarrier_.receivedSessions(),
                      StopReason::Normal);
        }
        return {};
    }

    const protocol::Guid sessionId = ready.auth.sessionId;
    if (!readyBarrier_.isExpected(sessionId)) {
        return {RoomError::SessionNotExpected, "会话不在 Ready 屏障中"};
    }

    if (!ready.ready) {
        readyBarrier_.clearReceived(sessionId);
        state_.readySessions = readyBarrier_.receivedSessions();
        return {};
    }
    if (ready.materialHash != state_.materialHash) {
        return {RoomError::MaterialMismatch, "Ready 素材哈希与 Prepare 不一致"};
    }

    status = readyBarrier_.acknowledge(sessionId, ready.epoch, ready.playbackId);
    if (!status.ok()) {
        return status;
    }
    state_.readySessions = readyBarrier_.receivedSessions();

    if (readyBarrier_.satisfied() && state_.hostReady && !allReadyEmitted_) {
        allReadyEmitted_ = true;
        emitEvent(RoomEventType::AllReady, readyBarrier_.receivedSessions(), StopReason::Normal);
    }
    return {};
}

RoomStatus FollowRoom::onScheduled(const protocol::Scheduled& scheduled)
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

RoomStatus FollowRoom::onStopped(const protocol::Stopped& stopped,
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

    // Follow 自动 EOF：第一个 Stopped 到来时 phase 还是 Playing/Paused/Scheduled
    // 则自动 beginStop，不需要 Host 发 HostCommand(Stop)。
    if (state_.phase != Phase::Stopping) {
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
        const protocol::Guid sessionId = stopped.auth.sessionId;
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
        state_.stoppedSessions = stopBarrier_.receivedSessions();
    } else if (stopped.reason != StopReason::Normal) {
        completeStop(stopped.reason, true);
        return {};
    } else {
        // Host 的 EOF 用独立布尔记录，不占用分播位（Host 与 Replica#0 的 sessionId 都是 0）。
        hostStopReceived_ = true;
    }

    markStopSatisfied(nowMonoUs);
    return {};
}

RoomStatus FollowRoom::rewindScheduledStart()
{
    if (!leader_) {
        return {RoomError::NotLeader, "节点不是 leader"};
    }
    if (state_.phase != Phase::Scheduled) {
        return {RoomError::InvalidPhase, "仅已排定可退回待起播"};
    }
    // 起播指令未被主播确认：整轮退回待起播，等待下一次起播触发。
    state_.phase = Phase::Preparing;
    state_.startAtHostMonoUs = 0;
    state_.playing = false;
    return {};
}

RoomStatus FollowRoom::onHostSnapshot(const protocol::HostPlaybackSnapshot& snapshot)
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

HostCommandOutcome FollowRoom::onHostCommand(const protocol::HostCommand& command,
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
    // Follow 禁止 seek：主播与分播都不接受，只有 Sync-Lock 主播端按开关放开。
    if (command.command == CommandType::Seek) {
        outcome.error = RoomError::InvalidCommand;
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

RoomStatus FollowRoom::pollTimeouts(MonoUs nowMonoUs)
{
    if (state_.phase != Phase::Stopping) {
        return {};
    }

    // 屏障已满足：进入轮间窗口，等满窗口才切下一素材（0 分播同样要等）。
    if (stopBarrierSatisfied()) {
        if (!interRoundArmed_ || interRoundDeadlineMonoUs_ == 0) {
            interRoundArmed_ = true;
            interRoundDeadlineMonoUs_ = nowMonoUs + interRoundWindowUs_;
            // 回执已齐，取消未回执兜底，避免把轮间窗口误判为屏障超时。
            stopTimeoutArmed_ = false;
        }
        if (nowMonoUs < interRoundDeadlineMonoUs_) {
            return {};
        }
        interRoundArmed_ = false;
        interRoundDeadlineMonoUs_ = 0;
        const bool aborted = stopAbortedPending_;
        stopAbortedPending_ = false;
        completeStop(aborted ? StopReason::Aborted : StopReason::Normal, aborted);
        return {};
    }

    if (!stopTimeoutArmed_) {
        return {};
    }
    if (nowMonoUs < stopDeadlineMonoUs_) {
        return {};
    }

    // 主播尚未 EOF（由分播掉线触发的兜底 Stop）：保持原有立即中止，避免主播多播一轮。
    if (hostStopExpected_ && !hostStopReceived_) {
        completeStop(StopReason::Aborted, true);
        return {RoomError::StopAborted, "Stopped 屏障超时"};
    }

    // 主播已 EOF：先由上层踢人；本地同时撤销缺失位，保证屏障与房间成员一致。
    // 随后仍留满轮间窗口，再以 Aborted 收尾。
    const std::vector<Guid> missing = stopBarrierMissingSessions();
    for (const Guid sessionId : missing) {
        stopBarrier_.revoke(sessionId);
    }
    state_.expectedSessions = stopBarrier_.expectedSessions();
    state_.stoppedSessions = stopBarrier_.receivedSessions();
    stopTimeoutArmed_ = false;
    stopAbortedPending_ = true;
    interRoundArmed_ = true;
    interRoundDeadlineMonoUs_ = nowMonoUs + interRoundWindowUs_;
    return {RoomError::StopAborted, "Stopped 屏障超时"};
}

void FollowRoom::markStopSatisfied(MonoUs nowMonoUs) noexcept
{
    if (state_.phase != Phase::Stopping || !stopBarrierSatisfied()) {
        return;
    }
    // 回执已齐：不再走“未回执”兜底。
    stopTimeoutArmed_ = false;
    if (interRoundArmed_) {
        return;
    }
    if (interRoundWindowUs_ == 0 && nowMonoUs != 0) {
        const bool aborted = stopAbortedPending_;
        stopAbortedPending_ = false;
        completeStop(aborted ? StopReason::Aborted : StopReason::Normal, aborted);
        return;
    }
    interRoundArmed_ = true;
    // nowMonoUs==0 时置 0，由下一次 pollTimeouts 用当前时钟起算。
    interRoundDeadlineMonoUs_ = nowMonoUs == 0 ? 0 : nowMonoUs + interRoundWindowUs_;
}

std::vector<Guid> FollowRoom::stopBarrierMissingSessions() const
{
    if (state_.phase != Phase::Stopping) {
        return {};
    }
    return stopBarrier_.missingSessions();
}

std::vector<Guid> FollowRoom::members() const
{
    return toVector(members_);
}

void FollowRoom::seedMembers(std::vector<Guid> members)
{
    members_.clear();
    for (const Guid sessionId : members) {
        if (validSession(sessionId)) {
            members_.insert(sessionId);
        }
    }
}

bool FollowRoom::replicaJoinAllowedInGap() const noexcept
{
    if (state_.phase == Phase::Idle) {
        return true;
    }
    return state_.phase == Phase::Stopping && hostStopReceived_;
}

bool FollowRoom::isGapNewcomer(Guid sessionId) const noexcept
{
    return gapNewcomers_.count(sessionId) != 0;
}

bool FollowRoom::stopBarrierSatisfied() const noexcept
{
    return stopBarrier_.satisfied() && (!hostStopExpected_ || hostStopReceived_);
}

bool FollowRoom::phaseAccepts(CommandType command) const
{
    const Phase phase = state_.phase;
    switch (command) {
    case CommandType::Play:
        return phase == Phase::Scheduled || phase == Phase::Playing ||
               phase == Phase::Paused;
    case CommandType::Pause:
        // R-35：暂停只是播放中的子状态，只能从播放中进入；未起播不存在暂停。
        return phase == Phase::Playing;
    case CommandType::Stop:
        // R-35：未起播没有暂停或终止动作；停止只能从播放/暂停进入，房间只能由主播退房解散。
        return phase == Phase::Playing || phase == Phase::Paused;
    case CommandType::Seek:
        return phase == Phase::Playing || phase == Phase::Paused;
    case CommandType::Previous:
    case CommandType::Next:
    case CommandType::Mute:
    case CommandType::Volume:
        return phase == Phase::Preparing || phase == Phase::Scheduled ||
               phase == Phase::Playing || phase == Phase::Paused;
    case CommandType::PlaylistLoop:
        // 控制设置：任何阶段都可改，下一次播完按新模式移动指针。
        return true;
    default:
        return false;
    }
}

bool FollowRoom::commandValueValid(const protocol::HostCommand& command) const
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
    case CommandType::PlaylistLoop:
        return command.value <= 2;
    default:
        return false;
    }
}

void FollowRoom::applyCommand(const protocol::HostCommand& command, MonoUs nowMonoUs)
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
    case CommandType::PlaylistLoop:
        state_.loopMode = static_cast<std::uint8_t>(command.value);
        break;
    default:
        break;
    }
}

void FollowRoom::beginStop(MonoUs nowMonoUs)
{
    // 幂等保护：可能被 Follow removeReplica 自动 beginStop 和 HostCommand(Stop) 重复触发
    if (state_.phase == Phase::Stopping) {
        return;
    }

    state_.phase = Phase::Stopping;
    state_.playing = false;
    state_.stoppedSessions.clear();

    // Stop 屏障只统计分播；Follow 模式下 Host 的 EOF 由独立布尔要求（Host 不占会话列表）。
    // R-33：轮间加入的新人已打标识，不进入本轮停播屏障。
    std::vector<Guid> stopExpected;
    stopExpected.reserve(state_.expectedSessions.size());
    for (const Guid sessionId : state_.expectedSessions) {
        if (gapNewcomers_.count(sessionId) == 0) {
            stopExpected.push_back(sessionId);
        }
    }
    state_.expectedSessions = stopExpected;
    stopBarrier_.reset(state_.epoch, state_.playbackId, state_.expectedSessions);
    hostStopExpected_ = !hostGone_;
    hostStopReceived_ = false;

    stopDeadlineMonoUs_ = nowMonoUs + stopTimeoutUs_;
    stopTimeoutArmed_ = true;
    interRoundDeadlineMonoUs_ = 0;
    interRoundArmed_ = false;
    stopAbortedPending_ = false;

    markStopSatisfied(nowMonoUs);
}

void FollowRoom::completeStop(StopReason reason, bool aborted)
{
    const std::vector<Guid> received = stopBarrier_.receivedSessions();
    state_.phase = Phase::Idle;
    state_.playing = false;
    state_.expectedSessions.clear();
    state_.readySessions.clear();
    state_.stoppedSessions.clear();
    state_.startAtHostMonoUs = 0;

    readyBarrier_.clear();
    stopBarrier_.clear();
    stopDeadlineMonoUs_ = 0;
    stopTimeoutArmed_ = false;
    interRoundDeadlineMonoUs_ = 0;
    interRoundArmed_ = false;
    stopAbortedPending_ = false;
    allReadyEmitted_ = false;
    readyEvictedSessions_.clear();
    hostStopExpected_ = false;
    hostStopReceived_ = false;

    emitEvent(aborted ? RoomEventType::StopAborted : RoomEventType::StopCompleted, received,
              reason);
}

void FollowRoom::emitEvent(RoomEventType type,
                           std::vector<Guid> sessions,
                           StopReason reason)
{
    events_.push_back(RoomEvent{type, state_.epoch, state_.playbackId, std::move(sessions),
                                reason});
}

const DedupEntry* FollowRoom::findDedup(OperationId operationId) const
{
    for (const DedupEntry& entry : dedup_) {
        if (entry.operationId == operationId) {
            return &entry;
        }
    }
    return nullptr;
}

bool FollowRoom::samePayload(const DedupEntry& entry,
                                   const protocol::HostCommand& command) const
{
    return entry.epoch == command.epoch && entry.playbackId == command.playbackId &&
           entry.hostSeq == command.hostSeq && entry.command == command.command &&
           entry.value == command.value;
}

void FollowRoom::remember(const protocol::HostCommand& command)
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

} // namespace syncplayer::servercatalog
