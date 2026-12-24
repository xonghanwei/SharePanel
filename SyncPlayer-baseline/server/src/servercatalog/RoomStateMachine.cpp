#include "syncplayer/servercatalog/RoomStateMachine.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace syncplayer::servercatalog {
namespace {

std::vector<Guid> toVector(const std::set<Guid>& values)
{
    return std::vector<Guid>(values.begin(), values.end());
}

void insertSorted(std::vector<Guid>& values, Guid sessionId)
{
    const auto position = std::lower_bound(values.begin(), values.end(), sessionId);
    if (position == values.end() || *position != sessionId) {
        values.insert(position, sessionId);
    }
}

void eraseSorted(std::vector<Guid>& values, Guid sessionId)
{
    const auto position = std::lower_bound(values.begin(), values.end(), sessionId);
    if (position != values.end() && *position == sessionId) {
        values.erase(position);
    }
}

bool containsSorted(const std::vector<Guid>& values, Guid sessionId)
{
    return std::binary_search(values.begin(), values.end(), sessionId);
}

bool validSession(Guid sessionId) noexcept
{
    return !protocol::isNullGuid(sessionId);
}

} // namespace

RoomStateMachine::RoomStateMachine(RoomId roomId, std::size_t dedupCapacity)
    : dedupCapacity_(dedupCapacity == 0 ? 1 : dedupCapacity)
{
    state_.roomId = roomId;
}

std::unique_ptr<IRoomMachine> RoomStateMachine::clone() const
{
    return std::make_unique<RoomStateMachine>(*this);
}

std::vector<Guid> RoomStateMachine::members() const
{
    return toVector(members_);
}

void RoomStateMachine::seedMembers(std::vector<Guid> members)
{
    members_.clear();
    for (const Guid sessionId : members) {
        if (validSession(sessionId)) {
            members_.insert(sessionId);
        }
    }
}

RoomStatus RoomStateMachine::removeReplica(Guid sessionId, MonoUs nowMonoUs)
{
    (void)nowMonoUs;
    return removeReplica(sessionId);
}

RoomStatus RoomStateMachine::removeHost()
{
    resetForHostDeparture();
    return {};
}

void RoomStateMachine::resetRoom()
{
    // 保留任期：清零 epoch 会让后续 CAS 以更低任期写入，被判 NotLeader 并 stepDown，
    // 房间解散后就再也进不了主播。
    const protocol::Epoch epoch = state_.epoch;
    const protocol::RoomId roomId = state_.roomId;
    const std::uint8_t syncStrictness = state_.syncStrictness;
    const std::uint8_t hostDisconnectAction = state_.hostDisconnectAction;
    state_ = RoomState{};
    // roomId 必须原样保留：恢复校验会比对快照 roomId 与 actor，清零会被判损坏。
    state_.roomId = roomId;
    state_.epoch = epoch;
    state_.syncStrictness = syncStrictness;
    state_.hostDisconnectAction = hostDisconnectAction;
    members_.clear();
    dedup_.clear();
    events_.clear();
    leader_ = false;
}

RoomStatus RoomStateMachine::onScheduled(const protocol::Scheduled& scheduled)
{
    (void)scheduled;
    if (!leader_) {
        return {RoomError::NotLeader, "节点不是 leader"};
    }
    // Sync-Lock 不使用 Scheduled；FollowRoom 覆写后允许。
    return {RoomError::InvalidPhase, "Sync-Lock 不支持 Scheduled"};
}

RoomStatus RoomStateMachine::onStopped(const protocol::Stopped& stopped,
                                       protocol::Role role,
                                       MonoUs nowMonoUs)
{
    (void)stopped;
    (void)role;
    (void)nowMonoUs;
    return {RoomError::InvalidPhase, "Sync-Lock 不使用 Stopped 屏障"};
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

RoomStatus RoomStateMachine::restore(const RoomState& state,
                                     const std::deque<DedupEntry>& dedup)
{
    if (state.roomId != state_.roomId) {
        return {RoomError::StorageCorrupt, "快照 roomId 与 actor 不一致"};
    }
    switch (state.phase) {
    case Phase::Idle:
    case Phase::Loaded:
    case Phase::Scheduled:
    case Phase::Playing:
    case Phase::Paused:
        break;
    default:
        return {RoomError::StorageCorrupt, "快照 phase 非法"};
    }
    if (state.volume > protocol::kMaxVolume) {
        return {RoomError::StorageCorrupt, "快照 volume 超过 100"};
    }

    state_ = state;
    // v5.6：恢复时把 ready 裁剪到 expected 内，并据 expected 重建成员集合。
    std::vector<Guid> clippedReady;
    for (const Guid sessionId : state_.readySessions) {
        if (containsSorted(state_.expectedSessions, sessionId)) {
            clippedReady.push_back(sessionId);
        }
    }
    std::sort(clippedReady.begin(), clippedReady.end());
    clippedReady.erase(std::unique(clippedReady.begin(), clippedReady.end()),
                       clippedReady.end());
    state_.readySessions = std::move(clippedReady);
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
    return {};
}

RoomStatus RoomStateMachine::addReplica(Guid sessionId)
{
    if (!validSession(sessionId)) {
        return {RoomError::SessionInvalid, "sessionId 必须在 1..254"};
    }
    if (!members_.insert(sessionId).second) {
        return {};
    }
    if (state_.phase == Phase::Loaded) {
        insertSorted(state_.expectedSessions, sessionId);
    }
    return {};
}

RoomStatus RoomStateMachine::removeReplica(Guid sessionId)
{
    if (!validSession(sessionId)) {
        return {RoomError::SessionInvalid, "sessionId 必须在 1..254"};
    }
    members_.erase(sessionId);
    eraseSorted(state_.expectedSessions, sessionId);
    eraseSorted(state_.readySessions, sessionId);
    eraseSorted(state_.stoppedSessions, sessionId);
    return {};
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
    if (prepare.playbackId == 0 || prepare.playbackId <= state_.playbackId) {
        return {RoomError::StalePlayback, "playbackId 必须大于当前轮次"};
    }

    state_.playbackId = prepare.playbackId;
    state_.materialId = prepare.materialId;
    state_.materialHash = prepare.materialHash;
    state_.playlistRevision = prepare.playlistRevision;
    state_.playlistIndex = prepare.playlistIndex;
    state_.phase = Phase::Loaded;
    state_.expectedSessions = toVector(members_);
    state_.readySessions.clear();
    state_.stoppedSessions.clear();
    state_.hostReady = false;
    state_.syncStrictness = prepare.syncStrictness;
    state_.startAtHostMonoUs = 0;
    state_.startPositionUs = prepare.startPositionUs;
    state_.positionUs = prepare.startPositionUs;
    state_.playing = false;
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
    if (state_.phase != Phase::Loaded) {
        return {RoomError::InvalidPhase, "Ready 仅允许在 Loaded"};
    }

    // 主播不进 Ready 掩码位（与分播 sessionId 0 冲突），单独用 hostReady 标记。
    if (ready.auth.role == protocol::Role::Host) {
        if (ready.ready && ready.materialHash != state_.materialHash) {
            return {RoomError::MaterialMismatch, "Ready 素材哈希与 Prepare 不一致"};
        }
        state_.hostReady = ready.ready;
        return {};
    }

    const protocol::Guid sessionId = ready.auth.sessionId;
    if (!validSession(sessionId) || members_.find(sessionId) == members_.end()) {
        return {RoomError::SessionNotExpected, "会话不在房间成员中"};
    }
    if (!ready.ready) {
        eraseSorted(state_.readySessions, sessionId);
        return {};
    }
    if (ready.materialHash != state_.materialHash) {
        return {RoomError::MaterialMismatch, "Ready 素材哈希与 Prepare 不一致"};
    }
    insertSorted(state_.readySessions, sessionId);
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
    if (state_.phase != Phase::Loaded && state_.phase != Phase::Scheduled &&
        state_.phase != Phase::Playing && state_.phase != Phase::Paused) {
        return {RoomError::InvalidPhase, "快照仅允许在 Loaded/Scheduled/Playing/Paused"};
    }
    if (snapshot.volume > protocol::kMaxVolume) {
        return {RoomError::InvalidCommand, "volume 超过 100"};
    }
    if (snapshot.playlistLoop > 2) {
        return {RoomError::InvalidCommand, "playlistLoop 超过 2"};
    }

    state_.controlRev = snapshot.controlRev;
    state_.positionUs = snapshot.positionUs;
    state_.volume = snapshot.volume;
    state_.muted = snapshot.muted;
    state_.playing = snapshot.playing;
    state_.loopMode = snapshot.playlistLoop;

    if (snapshot.playing && state_.phase != Phase::Playing) {
        state_.phase = Phase::Playing;
    } else if (!snapshot.playing && state_.phase == Phase::Playing) {
        state_.phase = Phase::Paused;
    }
    return {};
}

HostCommandOutcome RoomStateMachine::onHostCommand(const protocol::HostCommand& command,
                                                   MonoUs nowMonoUs)
{
    (void)nowMonoUs;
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
    if (!phaseAccepts(command.command)) {
        outcome.error = RoomError::InvalidPhase;
        return outcome;
    }

    applyCommand(command);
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
    (void)nowMonoUs;
    return {};
}

RoomStatus RoomStateMachine::finishServerStop(MonoUs nowMonoUs)
{
    (void)nowMonoUs;
    if (!leader_) {
        return {RoomError::NotLeader, "not leader"};
    }
    if (state_.phase == Phase::Idle) {
        return {};
    }
    // 只收尾已停播/停播中的旧轮次；Preparing/Loaded 属于下一轮，不能这里清掉。
    if (state_.phase != Phase::Playing && state_.phase != Phase::Paused &&
        state_.phase != Phase::Stopping) {
        return {RoomError::InvalidPhase, "server stop in unexpected phase"};
    }
    state_.phase = Phase::Idle;
    state_.playing = false;
    state_.positionUs = 0;
    state_.startPositionUs = 0;
    state_.expectedSessions.clear();
    state_.readySessions.clear();
    state_.stoppedSessions.clear();
    // 服务端 Stop 广播已占用 controlRev=N+1；收尾后把房间修订推进到同一值，
    // 否则下一轮主播 Play 提交仍会产生 N+1，客户端按重复修订丢弃，永远不起播。
    ++state_.controlRev;
    return {};
}

bool RoomStateMachine::phaseAccepts(CommandType command) const
{
    const Phase phase = state_.phase;
    switch (command) {
    case CommandType::Play:
        return phase == Phase::Loaded || phase == Phase::Playing || phase == Phase::Paused;
    case CommandType::Pause:
    case CommandType::Stop:
    case CommandType::Seek:
        return phase == Phase::Playing || phase == Phase::Paused;
    case CommandType::Previous:
    case CommandType::Next:
        return phase == Phase::Loaded || phase == Phase::Playing || phase == Phase::Paused;
    // 纯控制类命令与是否加载素材无关：空闲态也必须接受，否则界面已生效而房间状态分叉。
    case CommandType::Mute:
    case CommandType::Volume:
    case CommandType::PlaylistLoop:
        return true;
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
    case CommandType::PlaylistLoop:
        return command.value <= 2;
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

void RoomStateMachine::applyCommand(const protocol::HostCommand& command)
{
    switch (command.command) {
    case CommandType::Play:
        if (command.value != 0) {
            state_.positionUs = command.value;
        }
        state_.phase = Phase::Playing;
        state_.playing = true;
        break;
    case CommandType::Pause:
        if (command.value != 0) {
            state_.positionUs = command.value;
        }
        state_.phase = Phase::Paused;
        state_.playing = false;
        break;
    case CommandType::Stop:
        state_.phase = Phase::Idle;
        state_.playing = false;
        state_.positionUs = 0;
        state_.startPositionUs = 0;
        state_.expectedSessions.clear();
        state_.readySessions.clear();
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
    case CommandType::PlaylistLoop:
        state_.loopMode = static_cast<std::uint8_t>(command.value);
        break;
    case CommandType::Previous:
    case CommandType::Next:
        // 游标推进与换素材由房间服务在提交后统一完成。
        break;
    default:
        break;
    }
}

bool RoomStateMachine::resetForHostDeparture()
{
    const bool dirty = state_.phase != Phase::Idle || state_.playing ||
        state_.playbackId != 0 || !state_.materialHash.empty() ||
        state_.positionUs != 0 || !state_.expectedSessions.empty() ||
        !state_.readySessions.empty();
    if (!dirty) {
        return false;
    }
    state_.phase = Phase::Idle;
    state_.playing = false;
    state_.playbackId = 0;
    state_.materialId.clear();
    state_.materialHash.clear();
    state_.playlistIndex = 0;
    state_.startPositionUs = 0;
    state_.startAtHostMonoUs = 0;
    state_.positionUs = 0;
    state_.expectedSessions.clear();
    state_.readySessions.clear();
    state_.stoppedSessions.clear();
    state_.muted = false;
    state_.volume = 0;
    return true;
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

} // namespace syncplayer::servercatalog
