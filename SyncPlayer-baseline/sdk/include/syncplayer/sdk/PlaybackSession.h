#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/sdk/ILightingPlayerPort.h"
#include "syncplayer/sdk/ILightingPort.h"
#include "syncplayer/sdk/IMaterialPort.h"
#include "syncplayer/sdk/IPlayerPort.h"
#include "syncplayer/sdk/PlayerClient.h"

namespace syncplayer::sdk {

struct PlaybackControllerConfig {
    // 位置误差严格大于该值才 seek。帧同步要求高：120ms 约为 25fps 的 3 帧。
    // 落后（本端慢于目标）超过该值才前跳纠偏。
    protocol::PositionUs driftThresholdUs = 500000;
    // 超前（本端快于目标）超过该值才回拉纠偏。回拉必然退回关键帧重新解码，
    // 代价远大于前跳，阈值放宽形成迟滞，避免小偏差反复 seek 抖动。
    protocol::PositionUs backwardDriftThresholdUs = 1000000;
    // seek 目标的前置补偿：定位/解码本身耗时（素材越大越久），
    // 目标追加 100ms 提前量，避免分播每次纠偏后仍系统性落后。
    protocol::PositionUs seekLeadUs = 100000;
    // 晚加入/换素材起播的前置补偿：定位会落在目标之前的关键帧上，
    // 提前量需覆盖一个 GOP（素材越大越明显），否则分播固定落后约 0.5 秒。
    protocol::PositionUs joinLeadUs = 500000;
    // 主播时间码兜底间隔：默认 10Hz。固定 20Hz 口径已作废；
    // 关键帧触发的全量状态上报由主播快照承担，时间码只做兜底。
    protocol::MonoUs timecodeIntervalUs = 100000;
    // 到点起播：Play 控制不再"收到即起播"，而是按"服务器裁决时刻 + 提前量"
    // 换算成本地时刻统一到点起播，主/分播同时出画。关闭后回到收到即起播。
    bool scheduledStartEnabled = true;
    // 到点起播的提前量：需覆盖主播点击到命令落地的网络往返，200ms 足够且无感。
    protocol::MonoUs scheduledStartLeadUs = 200000;
    // 主播发 Play 前等待"所有预期分播 Ready"的上限（0=不等待）。
    // 4K 等大素材预热可达数秒，这里只做短等待：超时则照常起播并记录日志。
    protocol::MonoUs waitReadyUs = 2000000;
    // 灯光文件下载/校验端口；为空时视为本端不支持灯光。
    ILightingPort* lightingPort = nullptr;
    // 灯光回放端口（artnet_sdk 适配器）；为空时视为本端不支持灯光。
    ILightingPlayerPort* lightingPlayer = nullptr;
    // Prepare 首句钩子：门面在按 syncStrictness 选择会话前调用。
    // 供上层只在确认 Follow 后惰性构造灯光适配器并注入端口；
    // Sync-Lock 路径保持端口为空，绝不提前创建 artnet 输出对象。
    std::function<void(const protocol::Prepare&)> prepareHook;
};

// 门面与两个会话共享的非播放状态：错误文本、日志出口、加入拒绝回调。
struct PlaybackSharedState {
    std::string lastError;
    std::function<void(protocol::JoinResultCode)> joinRejectedHandler;
    std::function<void(const std::string&)> logHandler;
    // 服务端逐端音量下发（v5.1）：参数为 volume(0..100) 与 muted。
    std::function<void(int, bool)> portVolumeHandler;
    // 服务端手动触发的灯光复位（v5.4）。
    std::function<void()> lightingResetHandler;
    // 服务端灯光库明细（v5.2，只读展示）。
    std::function<void(const protocol::LightingLibrary&)> lightingLibraryHandler;
    // 服务端踢出通知（v5.3）：上层据此重连但不自动进房。
    std::function<void(std::uint8_t)> kickedHandler;
};

// 播放会话：Follow / Sync-Lock 各自实现，由 PlaybackController 在首个 Prepare
// 按 syncStrictness 选定后串行调用。所有方法要求在同一事件线程调用。
class IPlaybackSession {
public:
    virtual ~IPlaybackSession() = default;

    // 0=Follow，1=Sync-Lock。
    virtual int syncStrictness() const noexcept = 0;

    // 生命周期与事件
    virtual void tick() {}
    virtual void onJoined(const protocol::JoinReply&) {}
    virtual void onResumed(const protocol::ResumeReply&) {}
    virtual void onSnapshot(const protocol::RoomSnapshot&) {}
    virtual void onPrepare(const protocol::Prepare&) {}
    virtual void onScheduled(const protocol::Scheduled&) {}
    virtual void onLightingConfig(const protocol::LightingConfig&) {}
    virtual void onTimecode(const protocol::Timecode&) {}
    virtual void onControl(const protocol::ControlEvent&) {}
    virtual void onHostCommandResult(const protocol::HostCommandResult&) {}
    virtual void onPlaylistUpdate(const protocol::PlaylistUpdate&) {}
    virtual void onPlayerStateChanged(PlayerPortState, protocol::PositionUs) {}
    virtual void onPlayerError(const std::string&) {}
    virtual void onMaterialAcquired(const MaterialAcquireResult&) {}
    virtual void onDisconnected() {}
    // 运行期模式切换（服务端本应锁定）：门面在切换前调用，清空旧会话状态。
    virtual void resetForSessionSwitch() {}

    // 只读视图（门面公开 API 直接转发）
    virtual protocol::Epoch epoch() const noexcept { return 0; }
    virtual protocol::PlaybackId playbackId() const noexcept { return 0; }
    virtual protocol::ControlRev appliedControlRev() const noexcept { return 0; }
    virtual bool resyncing() const noexcept { return false; }
    virtual bool readySent() const noexcept { return false; }
    virtual bool prepared() const noexcept { return false; }
    virtual bool playing() const noexcept { return false; }
    // 当前房间阶段；上层据此判断是否处于进行中的轮次。
    virtual protocol::Phase phase() const noexcept { return protocol::Phase::Idle; }
    virtual const std::string& lastError() const noexcept
    {
        static const std::string empty;
        return empty;
    }
    virtual const std::string& preparedMaterialHash() const noexcept
    {
        static const std::string empty;
        return empty;
    }
    virtual const protocol::PlaylistUpdate& playlistUpdate() const noexcept
    {
        static const protocol::PlaylistUpdate empty;
        return empty;
    }
    virtual std::uint32_t playlistIndex() const noexcept { return 0; }
    virtual protocol::PositionUs hostSamplePositionUs() const noexcept { return 0; }
    virtual protocol::MonoUs hostSampleMonoUs() const noexcept { return 0; }
    virtual bool hostSamplePlaying() const noexcept { return false; }
    virtual protocol::MonoUs hostSampleReceivedUs() const noexcept { return 0; }
    virtual protocol::PositionUs hostSampleFramePtsUs() const noexcept { return 0; }
    virtual protocol::MonoUs hostSampleFramePresentServerUs() const noexcept { return 0; }
    virtual std::uint64_t hostSamplePresentedFrames() const noexcept { return 0; }
    virtual std::uint64_t hostSampleDroppedFrames() const noexcept { return 0; }
    virtual protocol::MonoUs lastStartPlannedServerUs() const noexcept { return 0; }
    virtual protocol::MonoUs lastStartActualServerUs() const noexcept { return 0; }
    virtual protocol::MonoUs localToServerUs(protocol::MonoUs localUs) const
    {
        return localUs;
    }
    virtual std::uint8_t mirrorPlaylistLoop() const noexcept { return 1; }
    virtual bool mirrorAutoPlay() const noexcept { return false; }
    virtual bool scheduledStartEnabled() const noexcept { return false; }
    virtual void setScheduledStartEnabled(bool) noexcept {}
    virtual void setAutoPlayAfterPrepare(bool) noexcept {}

    // 主播控制（经 HostCommand 提交）
    virtual bool play() { return false; }
    virtual bool pause() { return false; }
    virtual bool stop() { return false; }
    virtual bool next() { return false; }
    virtual bool previous() { return false; }
    virtual bool setPlaylistLoop(std::uint8_t) { return false; }
    // 主播静音/音量：本地已由播放端口应用，这里只负责经 HostCommand 通知分播。
    virtual bool setMuted(bool) { return false; }
    virtual bool setVolume(int) { return false; }
};

} // namespace syncplayer::sdk
