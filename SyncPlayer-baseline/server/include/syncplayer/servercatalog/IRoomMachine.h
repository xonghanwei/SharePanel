#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

#include "syncplayer/servercatalog/RoomState.h"

namespace syncplayer::servercatalog {

// 房间状态机接口：Sync-Lock 与 Follow 各自实现，互不共享阶段推进逻辑。
// RoomActor 只负责持久化、CAS 与发布，不感知具体模式。
class IRoomMachine {
public:
    virtual ~IRoomMachine() = default;

    // 深拷贝：RoomActor 用副本做状态变更，CAS 成功后再替换。
    virtual std::unique_ptr<IRoomMachine> clone() const = 0;

    virtual const RoomState& state() const noexcept = 0;
    virtual const std::deque<DedupEntry>& dedupEntries() const noexcept = 0;
    virtual const std::vector<RoomEvent>& events() const noexcept = 0;
    virtual void clearEvents() = 0;

    virtual void setLeader(bool leader) noexcept = 0;
    virtual bool isLeader() const noexcept = 0;
    virtual RoomStatus adoptEpoch(Epoch epoch) = 0;
    virtual RoomStatus restore(const RoomState& state,
                               const std::deque<DedupEntry>& dedup) = 0;

    virtual RoomStatus addReplica(Guid sessionId) = 0;
    virtual RoomStatus removeReplica(Guid sessionId, MonoUs nowMonoUs) = 0;
    virtual RoomStatus removeHost() = 0;
    virtual void resetRoom() = 0;
    // 指针前移：只由编排层在收到主播“播完当前素材”回执时调用；仅写索引，不改阶段/屏障。
    virtual RoomStatus advancePlaylistIndex(std::uint32_t index)
    {
        (void)index;
        return {};
    }

    virtual RoomStatus onPrepare(const protocol::Prepare& prepare) = 0;
    virtual RoomStatus onReady(const protocol::Ready& ready) = 0;
    virtual RoomStatus onScheduled(const protocol::Scheduled& scheduled) = 0;
    virtual RoomStatus onStopped(const protocol::Stopped& stopped,
                                 protocol::Role role,
                                 MonoUs nowMonoUs) = 0;
    virtual RoomStatus onHostSnapshot(const protocol::HostPlaybackSnapshot& snapshot) = 0;
    // Sync-Lock：服务端下发 Stop 后的收尾（Playing/Paused/Stopping → Idle）。
    // Follow 的收尾由 Stopped 屏障推进，默认不支持。
    virtual RoomStatus finishServerStop(MonoUs nowMonoUs)
    {
        (void)nowMonoUs;
        return {RoomError::InvalidPhase, "当前模式不支持服务端停播收尾"};
    }
    // 起播下发后未收到主播应答：整轮退回待起播（Preparing）。仅 Follow 支持。
    virtual RoomStatus rewindScheduledStart()
    {
        return {RoomError::InvalidPhase, "当前模式不支持退回待起播"};
    }
    virtual HostCommandOutcome onHostCommand(const protocol::HostCommand& command,
                                             MonoUs nowMonoUs) = 0;
    virtual RoomStatus pollTimeouts(MonoUs nowMonoUs) = 0;

    // Follow：播完等回执上限与当前缺失掩码；Sync-Lock 默认无操作/无缺失。
    virtual void setStopBarrierTimeout(MonoUs timeoutUs) noexcept { (void)timeoutUs; }
    // Follow：轮间加入/等回执窗口；屏障满足后留满该窗口才切下一素材。Sync-Lock 无操作。
    virtual void setInterRoundWindowUs(MonoUs intervalUs) noexcept { (void)intervalUs; }
    // Follow：起播判定时因未发 Ready 被移出本轮的会话（由服务端取走并请出房间）。
    virtual std::vector<Guid> takeReadyEvictedSessions() noexcept { return {}; }
    virtual std::vector<Guid> stopBarrierMissingSessions() const { return {}; }
    // 当前是否处于“可加入的轮间间隙”（无进行中轮次）。
    virtual bool replicaJoinAllowedInGap() const noexcept
    {
        return state().phase == protocol::Phase::Idle;
    }
    // R-33/R-36：收尾/轮间加入的“轮间新人”标识；默认非 Follow 无此概念。
    virtual bool isGapNewcomer(Guid) const noexcept { return false; }

    // 模式切换（仅在 Idle 首次 Prepare 时由 RoomActor 调用）：保留在线成员与持久化状态。
    virtual std::vector<Guid> members() const = 0;
    virtual void seedMembers(std::vector<Guid> members) = 0;
};

} // namespace syncplayer::servercatalog
