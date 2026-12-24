#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/servercatalog/IRoomMachine.h"
#include "syncplayer/servercatalog/RoomStateMachine.h"
#include "syncplayer/storage/IRoomStateStore.h"

namespace syncplayer::servercatalog {

// Actor 的下行出口；只在 CAS 成功后调用。
class IRoomPublisher {
public:
    virtual ~IRoomPublisher() = default;

    virtual void publishCommitted(const RoomState& state) = 0;
    virtual void publishEvent(const RoomEvent& event) = 0;
    virtual void publishControl(const protocol::ControlEvent& event) = 0;
};

// 每房间一个，所有方法必须在同一执行线程串行调用。
// 关键状态变更：machine 副本变更 -> 编码 -> store CAS -> 替换本地 -> 发布。
class RoomActor {
public:
    RoomActor(RoomId roomId,
              storage::IRoomStateStore& store,
              IRoomPublisher& publisher,
              std::size_t dedupCapacity = kDefaultDedupCapacity);

    // 构造后调用一次；NotFound 视为空房间。
    RoomStatus load();
    // epoch 必须严格大于已加载 epoch；成功后持久化新任期并打开写路径。
    RoomStatus becomeLeader(Epoch epoch, std::uint64_t leaderRevision = 0);
    void stepDown();

    bool isLeader() const noexcept { return leader_; }
    Epoch epoch() const noexcept { return machine_->state().epoch; }
    std::uint64_t revision() const noexcept { return revision_; }
    const RoomState& state() const noexcept { return machine_->state(); }
    const IRoomMachine& machine() const noexcept { return *machine_; }

    // 首次 Prepare 时按声明锁定实现；已在非 Idle 阶段时只允许同模式。
    RoomStatus ensureMode(std::uint8_t syncStrictness);

    RoomStatus addReplica(Guid sessionId);
    RoomStatus removeReplica(Guid sessionId);
    // 主播离房/掉线时清空房间播放状态并持久化（分播收到的快照随之为空闲）。
    RoomStatus resetForHostDeparture();
    // 房间转空：一次性初始化状态、成员、屏障与计时；保留 leader 身份。
    RoomStatus resetRoom();
    RoomStatus prepare(const protocol::Prepare& prepare);
    // 指针前移：收到主播播完回执时由编排层调用，只更新索引并持久化。
    RoomStatus advancePlaylistIndex(std::uint32_t index);
    RoomStatus ready(const protocol::Ready& ready);
    RoomStatus scheduled(const protocol::Scheduled& scheduled);
    RoomStatus stopped(const protocol::Stopped& stopped,
                       protocol::Role role,
                       MonoUs nowMonoUs);
    RoomStatus hostSnapshot(const protocol::HostPlaybackSnapshot& snapshot);
    RoomStatus finishServerStop(MonoUs nowMonoUs);
    // 起播指令未被主播确认：整轮退回待起播。
    RoomStatus rewindScheduledStart();
    HostCommandOutcome hostCommand(const protocol::HostCommand& command, MonoUs nowMonoUs);
    RoomStatus pollTimeouts(MonoUs nowMonoUs);
    // Follow 播完回执上限/轮间窗口/缺失掩码/轮间加入查询；非 Follow 机器为空操作。
    void setStopBarrierTimeout(MonoUs timeoutUs) noexcept;
    void setInterRoundWindowUs(MonoUs intervalUs) noexcept;
    std::vector<Guid> takeReadyEvictedSessions() noexcept;
    std::vector<Guid> stopBarrierMissingSessions() const;
    bool replicaJoinAllowedInGap() const noexcept;
    bool isGapNewcomer(Guid sessionId) const noexcept;

private:
    static std::unique_ptr<IRoomMachine> makeMachine(RoomId roomId,
                                                     std::uint8_t syncStrictness,
                                                     std::size_t dedupCapacity);
    RoomStatus persistAndInstall(std::unique_ptr<IRoomMachine> candidate);
    void publishCommitted(const protocol::ControlEvent* control = nullptr);
    void reloadAfterTimeout();
    RoomStatus storeFailure(const storage::StoreResult& result);

    RoomId roomId_;
    storage::IRoomStateStore& store_;
    IRoomPublisher& publisher_;
    std::size_t dedupCapacity_;
    std::unique_ptr<IRoomMachine> machine_;
    std::uint64_t revision_ = 0;
    std::uint64_t leaderRevision_ = 0;
    // 模式切换会重建机器：保存配置并在新机器上重新应用。
    MonoUs stopBarrierTimeoutUs_ = 0;
    MonoUs interRoundWindowUs_ = 0;
    std::vector<std::uint8_t> lastPayload_;
    bool hasCommittedState_ = false;
    bool leader_ = false;
};

} // namespace syncplayer::servercatalog
