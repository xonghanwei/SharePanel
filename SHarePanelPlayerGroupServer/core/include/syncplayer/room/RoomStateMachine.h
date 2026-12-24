#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

#include "syncplayer/room/BarrierTracker.h"
#include "syncplayer/room/RoomState.h"

namespace syncplayer::room {

// 纯 C++ 房间状态机：阶段、掩码、任期与命令幂等。
// 不做存储 CAS、广播或定时；这些由 RoomActor 根据返回值与事件完成。
class RoomStateMachine {
public:
    explicit RoomStateMachine(RoomId roomId,
                              std::size_t dedupCapacity = kDefaultDedupCapacity);

    const RoomState& state() const noexcept { return state_; }
    const std::deque<DedupEntry>& dedupEntries() const noexcept { return dedup_; }
    const std::vector<RoomEvent>& events() const noexcept { return events_; }
    void clearEvents() { events_.clear(); }

    void setLeader(bool leader) noexcept { leader_ = leader; }
    bool isLeader() const noexcept { return leader_; }
    RoomStatus adoptEpoch(Epoch epoch);
    void setStopBarrierTimeout(MonoUs timeoutUs) noexcept;

    // 从持久化快照恢复；恢复后为 follower，且不补发历史事件。
    RoomStatus restore(const RoomState& state,
                       const std::deque<DedupEntry>& dedup);
    // 恢复 Stopping 阶段后重新武装超时计时器。
    void rearmStopTimeout(MonoUs nowMonoUs) noexcept;

    RoomStatus addReplica(SessionId sessionId);
    RoomStatus removeReplica(SessionId sessionId, MonoUs nowMonoUs);
    RoomStatus removeHost();
    void resetRoom();

    RoomStatus onPrepare(const protocol::Prepare& prepare);
    RoomStatus onReady(const protocol::Ready& ready);
    RoomStatus onScheduled(const protocol::Scheduled& scheduled);
    RoomStatus onStopped(const protocol::Stopped& stopped,
                         protocol::Role role,
                         MonoUs nowMonoUs);
    RoomStatus onHostSnapshot(const protocol::HostPlaybackSnapshot& snapshot);
    HostCommandOutcome onHostCommand(const protocol::HostCommand& command, MonoUs nowMonoUs);
    RoomStatus pollTimeouts(MonoUs nowMonoUs);

private:
    RoomStatus checkEpoch(Epoch epoch) const;
    RoomStatus checkPlayback(PlaybackId playbackId) const;
    bool phaseAccepts(CommandType command) const;
    bool commandValueValid(const protocol::HostCommand& command) const;
    void applyCommand(const protocol::HostCommand& command, MonoUs nowMonoUs);
    void beginStop(MonoUs nowMonoUs);
    void completeStop(StopReason reason, bool aborted);
    // Host 与 Replica#0 的 sessionId 都是 0，无法用位掩码区分；
    // 因此 Host 的 EOF 用独立布尔表示，屏障满足 = 分播收齐 && Host 已回（若需要）。
    bool stopBarrierSatisfied() const noexcept;
    void emitEvent(RoomEventType type, std::uint8_t mask, StopReason reason);
    const DedupEntry* findDedup(OperationId operationId) const;
    bool samePayload(const DedupEntry& entry, const protocol::HostCommand& command) const;
    void remember(const protocol::HostCommand& command);

    RoomState state_;
    std::uint8_t memberMask_ = 0;
    bool leader_ = false;
    std::size_t dedupCapacity_;
    std::deque<DedupEntry> dedup_;
    std::vector<RoomEvent> events_;
    BarrierTracker readyBarrier_;
    BarrierTracker stopBarrier_;
    MonoUs stopDeadlineMonoUs_ = 0;
    MonoUs stopTimeoutUs_ = kDefaultStopBarrierTimeoutUs;
    bool stopTimeoutArmed_ = false;
    bool allReadyEmitted_ = false;
    // Host 是否已离开房间；Host 离开后 Stop 屏障不再等待其 EOF。
    bool hostGone_ = false;
    bool hostStopExpected_ = false;
    bool hostStopReceived_ = false;
};

} // namespace syncplayer::room
