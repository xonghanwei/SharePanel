#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/room/RoomStateMachine.h"
#include "syncplayer/storage/IRoomStateStore.h"

namespace syncplayer::room {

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
    Epoch epoch() const noexcept { return machine_.state().epoch; }
    std::uint64_t revision() const noexcept { return revision_; }
    const RoomState& state() const noexcept { return machine_.state(); }
    const RoomStateMachine& machine() const noexcept { return machine_; }

    RoomStatus addReplica(SessionId sessionId);
    RoomStatus removeReplica(SessionId sessionId, MonoUs nowMonoUs);
    RoomStatus removeHost();
    // 所有成员离开后清空房间快照。必须走一次持久化并递增 epoch：
    // 仅改内存会导致 revision 与存储失配（后续 CAS 冲突降级），
    // epoch 归零也会让新客户端按协议拒绝 JoinReply。
    RoomStatus resetRoom();
    RoomStatus prepare(const protocol::Prepare& prepare);
    RoomStatus ready(const protocol::Ready& ready);
    RoomStatus scheduled(const protocol::Scheduled& scheduled);
    RoomStatus stopped(const protocol::Stopped& stopped,
                       protocol::Role role,
                       MonoUs nowMonoUs);
    RoomStatus hostSnapshot(const protocol::HostPlaybackSnapshot& snapshot);
    HostCommandOutcome hostCommand(const protocol::HostCommand& command, MonoUs nowMonoUs);
    RoomStatus pollTimeouts(MonoUs nowMonoUs);
    // 恢复 Stopping 阶段后重新武装屏障超时；仅改内存计时，不写存储。
    RoomStatus rearmStopTimeout(MonoUs nowMonoUs);

private:
    RoomStatus persistAndInstall(RoomStateMachine& candidate);
    void publishCommitted(const protocol::ControlEvent* control = nullptr);
    void reloadAfterTimeout();
    RoomStatus storeFailure(const storage::StoreResult& result);

    RoomId roomId_;
    storage::IRoomStateStore& store_;
    IRoomPublisher& publisher_;
    std::size_t dedupCapacity_;
    RoomStateMachine machine_;
    std::uint64_t revision_ = 0;
    std::uint64_t leaderRevision_ = 0;
    std::vector<std::uint8_t> lastPayload_;
    bool hasCommittedState_ = false;
    bool leader_ = false;
};

} // namespace syncplayer::room
