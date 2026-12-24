#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/servercatalog/RoomActor.h"
#include "syncplayer/servercatalog/RoomState.h"
#include "syncplayer/storage/IRoomStateStore.h"

namespace syncplayer::servercatalog {

// P3c：房间运行时状态宿主。RoomRuntime 只通过这三个回调把已提交结果交回编排层，
// 不感知消息、下发与连接。
class IRoomRuntimeHost {
public:
    virtual ~IRoomRuntimeHost() = default;

    virtual void onCommitted(RoomId roomId, const RoomState& state) = 0;
    virtual void onEvent(RoomId roomId, const RoomEvent& event) = 0;
    virtual void onControl(RoomId roomId, const protocol::ControlEvent& control) = 0;
};

// 把 RoomActor 的发布出口绑定到指定房间的状态宿主。
class RoomRuntimePublisher final : public IRoomPublisher {
public:
    RoomRuntimePublisher(IRoomRuntimeHost& host, RoomId roomId);

    void publishCommitted(const RoomState& state) override;
    void publishEvent(const RoomEvent& event) override;
    void publishControl(const protocol::ControlEvent& event) override;

private:
    IRoomRuntimeHost& host_;
    RoomId roomId_;
};

// 每房运行时状态容器：状态机（RoomActor）与播放镜像/Follow 窗口等瞬时数据。
// 所有权从 P3c 起迁到 RoomManager；RoomPlaybackService 只通过 IRoomRuntimeOwner 读写。
struct RoomRuntime {
    RoomRuntime(RoomId roomId,
                storage::IRoomStateStore& store,
                IRoomRuntimeHost& host,
                std::size_t dedupCapacity);

    RoomRuntime(const RoomRuntime&) = delete;
    RoomRuntime& operator=(const RoomRuntime&) = delete;

    RoomId roomId;
    RoomRuntimePublisher publisher;
    std::unique_ptr<RoomActor> actor;
    // 编排层配置（Follow 默认模式、超时上限）是否已套用；与创建者无关，只套用一次。
    bool orchestrationConfigured = false;
    // v5.6：房内槽位表（会话 id → {slot, role}），只用于容量计数与展示，不参与心跳/就绪判定。
    std::map<Guid, std::pair<std::uint8_t, protocol::Role>> memberSlots;
    RoomState lastPublished;
    bool hasPublished = false;
    PlaybackId timecodePlaybackId = 0;
    std::uint32_t timecodeSeq = 0;
    // 已下发的素材列表版本，用于目录变化时补发 PlaylistUpdate。
    std::uint64_t playlistRevisionSent = 0;
    // 最近一次主播播放快照的锚点：位置与到达服务器的时间。
    bool hasSnapshot = false;
    PositionUs snapshotPositionUs = 0;
    MonoUs snapshotArrivalUs = 0;
    // 服务端自跑的主播状态镜像：位置锚点 + 5Hz 时间码广播。
    struct MirrorClock {
        bool valid = false;
        PositionUs positionUs = 0;
        MonoUs anchorMonoUs = 0;
        bool playing = false;
        // 镜像锚点所属轮次：换轮必须重锚，禁止沿用上一轮的锚点继续外推。
        PlaybackId playbackId = 0;
        // 主播上报的“当前位置之后最近关键帧”，随快照/时间码下发给分播作定位参考。
        PositionUs nextKeyframeUs = 0;
        // 主播最近实际呈现帧的身份与累计帧数：镜像时间码必须透传，分播 F12 才能算帧差。
        PositionUs lastFramePtsUs = 0;
        MonoUs lastFramePresentServerUs = 0;
        std::uint64_t presentedFrames = 0;
        std::uint64_t droppedFrames = 0;
    };
    MirrorClock mirror;
    // 主播自然播完（位置归零）后置位：镜像保持清零并停止继续下发旧位置，
    // 直到下一次 Play 或新一轮时间码解除；暂停不置位（位置保留）。
    bool mirrorEnded = false;
    // 播完通知幂等记录（v5.5）：显式通知与快照启发式共用，保证同一轮只清零一次。
    struct FinishRecord {
        bool handled = false;
        // 处理中标志：进入清零流程前置位，防止重入导致二次清零。
        bool inProgress = false;
        Epoch epoch = 0;
        PlaybackId playbackId = 0;
        PositionUs finishPositionUs = 0;
        MonoUs serverMonoUs = 0;
        // 已回执的镜像位置（正常为 0），重复通知原样回放。
        PositionUs ackPositionUs = 0;
    };
    FinishRecord finish;
    MonoUs lastMirrorBroadcastUs = 0;
    std::uint32_t mirrorSampleSeq = 0;
    // 主播工具栏自动播放开关镜像（加入快照一次下发）。
    bool autoPlay = false;
    // 主播状态上报日志节流：时间码 20Hz，最多每秒一条路由埋点。
    MonoUs lastHostStateLogUs = 0;
    // 本轮 hostCommand 期间由 publishControl 填写的统一起播时刻；用于回执给主播。
    MonoUs pendingStartAtServerMonoUs = 0;
    // Follow：无分播等待窗口的截止时刻；到点仍无分播则让主播单独起播。
    MonoUs followAutoStartDeadlineUs = 0;
    bool followAutoStartArmed = false;
    // Phase 4：每个 Host entry 的初始加入窗口；以及是否已开始过轮次。
    bool followEntryWindowOpen = false;
    MonoUs followEntryWindowDeadlineUs = 0;
    bool followRoundStarted = false;
    // 进入 Stopping 的服务端时刻：超时日志记录实际等待时长。
    MonoUs followStopStartedUs = 0;
    // 初始窗口内主播的点选：先记下，窗口关闭时由服务端统一下发 Prepare。
    std::string followDeferredSelectHash;
};

// 运行时状态所有者：同一房间只允许一个 owner 持有，避免双份状态与双执行。
class IRoomRuntimeOwner {
public:
    virtual ~IRoomRuntimeOwner() = default;

    // 房间未启用该 owner 时返回 nullptr，由调用方回退到自持存储。
    virtual RoomRuntime* ensureRuntime(RoomId roomId, bool* created) = 0;
    virtual RoomRuntime* findRuntime(RoomId roomId) const = 0;
    virtual void forEachRoom(const std::function<void(RoomId, RoomRuntime&)>& fn) = 0;
};

// 进程内自持存储：灰度关闭时沿用旧行为，由 RoomPlaybackService 持有。
class RoomRuntimeStore final : public IRoomRuntimeOwner {
public:
    RoomRuntimeStore(storage::IRoomStateStore& store,
                     IRoomRuntimeHost& host,
                     std::size_t dedupCapacity);

    RoomRuntime* ensureRuntime(RoomId roomId, bool* created) override;
    RoomRuntime* findRuntime(RoomId roomId) const override;
    void forEachRoom(const std::function<void(RoomId, RoomRuntime&)>& fn) override;

private:
    storage::IRoomStateStore& store_;
    IRoomRuntimeHost& host_;
    std::size_t dedupCapacity_;
    std::map<RoomId, std::unique_ptr<RoomRuntime>> rooms_;
};

} // namespace syncplayer::servercatalog
