#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <set>
#include <vector>

#include "syncplayer/servercatalog/IRoomMachine.h"
#include "syncplayer/servercatalog/RoomState.h"

namespace syncplayer::servercatalog {

// Sync-Lock 状态机（备份基线行为）：四态、Ready 仅上报不阻塞、Host Stop 立即 Idle。
// 不做存储 CAS、广播或定时；这些由 RoomActor 根据返回值完成。
class RoomStateMachine final : public IRoomMachine {
public:
    explicit RoomStateMachine(RoomId roomId,
                              std::size_t dedupCapacity = kDefaultDedupCapacity);

    std::unique_ptr<IRoomMachine> clone() const override;

    const RoomState& state() const noexcept override { return state_; }
    const std::deque<DedupEntry>& dedupEntries() const noexcept override { return dedup_; }
    const std::vector<RoomEvent>& events() const noexcept override { return events_; }
    void clearEvents() override { events_.clear(); }

    void setLeader(bool leader) noexcept override { leader_ = leader; }
    bool isLeader() const noexcept override { return leader_; }
    RoomStatus adoptEpoch(Epoch epoch) override;

    // 从持久化快照恢复；恢复后为 follower，且不补发历史事件。
    RoomStatus restore(const RoomState& state,
                       const std::deque<DedupEntry>& dedup) override;

    RoomStatus addReplica(Guid sessionId) override;
    RoomStatus removeReplica(Guid sessionId);
    RoomStatus removeReplica(Guid sessionId, MonoUs nowMonoUs) override;
    RoomStatus removeHost() override;
    void resetRoom() override;

    // 主播离房/掉线：清空播放信息并回到空闲，播放列表参数保留。
    // 返回是否发生了状态变化。
    bool resetForHostDeparture();

    RoomStatus onPrepare(const protocol::Prepare& prepare) override;
    RoomStatus onReady(const protocol::Ready& ready) override;
    RoomStatus onScheduled(const protocol::Scheduled& scheduled) override;
    RoomStatus onStopped(const protocol::Stopped& stopped,
                         protocol::Role role,
                         MonoUs nowMonoUs) override;
    RoomStatus onHostSnapshot(const protocol::HostPlaybackSnapshot& snapshot) override;
    HostCommandOutcome onHostCommand(const protocol::HostCommand& command,
                                     MonoUs nowMonoUs) override;
    // Sync-Lock 服务端停播收尾：EOS/切首时服务端已下发 Stop，主播上报停止后房间
    // 停在 Paused，没有宿主命令把它推回 Idle；由房间服务显式收尾，下一项才能 Prepare。
    RoomStatus finishServerStop(MonoUs nowMonoUs) override;
    // 保留接口：Sync-Lock 四态模型下没有需要轮询的超时。
    RoomStatus pollTimeouts(MonoUs nowMonoUs) override;

    std::vector<Guid> members() const override;
    void seedMembers(std::vector<Guid> members) override;

private:
    RoomStatus checkEpoch(Epoch epoch) const;
    RoomStatus checkPlayback(PlaybackId playbackId) const;
    bool phaseAccepts(CommandType command) const;
    bool commandValueValid(const protocol::HostCommand& command) const;
    void applyCommand(const protocol::HostCommand& command);
    const DedupEntry* findDedup(OperationId operationId) const;
    bool samePayload(const DedupEntry& entry, const protocol::HostCommand& command) const;
    void remember(const protocol::HostCommand& command);

    RoomState state_;
    // v5.6：在线成员显式集合，取代 8 位成员掩码。
    std::set<Guid> members_;
    bool leader_ = false;
    std::size_t dedupCapacity_;
    std::deque<DedupEntry> dedup_;
    std::vector<RoomEvent> events_;
};

// 备份基线的 Sync-Lock 实现对外名称；行为保持不变。
using SyncLockRoom = RoomStateMachine;

} // namespace syncplayer::servercatalog
