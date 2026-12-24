#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <set>
#include <vector>

#include "syncplayer/servercatalog/BarrierTracker.h"
#include "syncplayer/servercatalog/IRoomMachine.h"
#include "syncplayer/servercatalog/RoomState.h"

namespace syncplayer::servercatalog {

// Follow 专用状态机：Preparing/Scheduled/Playing/Paused/Stopping。
// 与 Sync-Lock 的 RoomStateMachine 完全独立，不读取 syncStrictness 做运行期分支。
class FollowRoom final : public IRoomMachine {
public:
    explicit FollowRoom(RoomId roomId,
                        std::size_t dedupCapacity = kDefaultDedupCapacity);

    std::unique_ptr<IRoomMachine> clone() const override;

    const RoomState& state() const noexcept override { return state_; }
    const std::deque<DedupEntry>& dedupEntries() const noexcept override { return dedup_; }
    const std::vector<RoomEvent>& events() const noexcept override { return events_; }
    void clearEvents() override { events_.clear(); }

    void setLeader(bool leader) noexcept override { leader_ = leader; }
    bool isLeader() const noexcept override { return leader_; }
    RoomStatus adoptEpoch(Epoch epoch) override;
    void setStopBarrierTimeout(MonoUs timeoutUs) noexcept override;
    void setInterRoundWindowUs(MonoUs intervalUs) noexcept override;
    std::vector<Guid> takeReadyEvictedSessions() noexcept override;

    // 从持久化快照恢复；恢复后为 follower，且不补发历史事件。
    RoomStatus restore(const RoomState& state,
                       const std::deque<DedupEntry>& dedup) override;
    // 恢复 Stopping 阶段后重新武装超时计时器。
    void rearmStopTimeout(MonoUs nowMonoUs) noexcept;

    RoomStatus addReplica(Guid sessionId) override;
    RoomStatus removeReplica(Guid sessionId, MonoUs nowMonoUs) override;
    RoomStatus removeHost() override;
    void resetRoom() override;
    RoomStatus advancePlaylistIndex(std::uint32_t index) override;

    RoomStatus onPrepare(const protocol::Prepare& prepare) override;
    RoomStatus onReady(const protocol::Ready& ready) override;
    RoomStatus onScheduled(const protocol::Scheduled& scheduled) override;
    RoomStatus onStopped(const protocol::Stopped& stopped,
                         protocol::Role role,
                         MonoUs nowMonoUs) override;
    RoomStatus onHostSnapshot(const protocol::HostPlaybackSnapshot& snapshot) override;
    RoomStatus rewindScheduledStart() override;
    HostCommandOutcome onHostCommand(const protocol::HostCommand& command,
                                     MonoUs nowMonoUs) override;
    RoomStatus pollTimeouts(MonoUs nowMonoUs) override;

    // 播完屏障中尚未回执的分播会话（无屏障时为空）。
    std::vector<Guid> stopBarrierMissingSessions() const override;
    // Follow 仅在 Idle，或 Stopping 且 Host 已 EOF（主播已播完、分播未完）时允许加入。
    bool replicaJoinAllowedInGap() const noexcept override;
    // R-33/R-36：轮间新人标识；用于绑定路径区分“本房原成员”和“轮间新人”。
    bool isGapNewcomer(Guid sessionId) const noexcept override;

    std::vector<Guid> members() const override;
    void seedMembers(std::vector<Guid> members) override;

private:
    RoomStatus checkEpoch(Epoch epoch) const;
    RoomStatus checkPlayback(PlaybackId playbackId) const;
    bool phaseAccepts(CommandType command) const;
    bool commandValueValid(const protocol::HostCommand& command) const;
    void applyCommand(const protocol::HostCommand& command, MonoUs nowMonoUs);
    void beginStop(MonoUs nowMonoUs);
    void completeStop(StopReason reason, bool aborted);
    // Host 与 Replica#0 的 Guid 都是 0，无法用位掩码区分；
    // 因此 Host 的 EOF 用独立布尔表示，屏障满足 = 分播收齐 && Host 已回（若需要）。
    bool stopBarrierSatisfied() const noexcept;
    // 屏障满足时不立即结束本轮：进入/保持轮间窗口，等窗口到期再 completeStop。
    // nowMonoUs==0 表示当前无时钟（如 removeHost），由下一次 pollTimeouts 起算。
    void markStopSatisfied(MonoUs nowMonoUs) noexcept;
    void emitEvent(RoomEventType type, std::vector<Guid> sessions, StopReason reason);
    const DedupEntry* findDedup(OperationId operationId) const;
    bool samePayload(const DedupEntry& entry, const protocol::HostCommand& command) const;
    void remember(const protocol::HostCommand& command);

    RoomState state_;
    // v5.6：在线成员显式集合，取代 8 位成员掩码。
    std::set<Guid> members_;
    // R-33：收尾（轮间窗口）中加入的新成员，不参与本轮停播/播放完屏障；
    // 下一轮 Prepare 时清除，转为普通成员。
    std::set<Guid> gapNewcomers_;
    bool leader_ = false;
    std::size_t dedupCapacity_;
    std::deque<DedupEntry> dedup_;
    std::vector<RoomEvent> events_;
    BarrierTracker readyBarrier_;
    BarrierTracker stopBarrier_;
    MonoUs stopDeadlineMonoUs_ = 0;
    MonoUs stopTimeoutUs_ = kDefaultStopBarrierTimeoutUs;
    bool stopTimeoutArmed_ = false;
    // 轮间窗口：屏障满足后仍保持 Stopping，留出时间等回执收尾与晚到分播进门。
    MonoUs interRoundWindowUs_ = 1'000'000;
    MonoUs interRoundDeadlineMonoUs_ = 0;
    bool interRoundArmed_ = false;
    // 本轮是否以“未回执超时踢人”收尾；轮间窗口结束时据此发 StopAborted。
    bool stopAbortedPending_ = false;
    // 起播判定时未发 Ready 的会话：已从本轮屏障与成员中移除，待服务端请出房间。
    std::vector<Guid> readyEvictedSessions_;
    bool allReadyEmitted_ = false;
    // Host 是否已离开房间；Host 离开后 Stop 屏障不再等待其 EOF。
    bool hostGone_ = false;
    bool hostStopExpected_ = false;
    bool hostStopReceived_ = false;
};

} // namespace syncplayer::servercatalog
