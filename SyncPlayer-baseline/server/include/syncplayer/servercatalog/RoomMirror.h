#pragma once

#include <cstddef>
#include <limits>

#include "syncplayer/servercatalog/RoomRuntime.h"

namespace syncplayer::servercatalog {

// 播完通知的写入结果：编排层据此生成 PlaybackFinishedAck。
struct MirrorFinishOutcome {
    enum class Result {
        Cleared,
        AlreadyCleared,
        StaleRound,
    };
    Result result = Result::StaleRound;
    protocol::PositionUs mirrorPositionUs = 0;
};

// 一次快照/时间码应用结果：编排层只取结果做指标与日志。
struct MirrorApplyResult {
    std::size_t forwarded = 0;
    bool corrected = false;
    bool stale = false;
};

// 分播下行出口：由编排层实现（它持有会话表），房间管理者只调用，不直接碰连接。
class IRoomMirrorPublisher {
public:
    virtual ~IRoomMirrorPublisher() = default;
    virtual std::size_t publishTimecode(protocol::RoomId roomId,
                                        const protocol::Timecode& timecode) = 0;
    virtual std::size_t publishControl(protocol::RoomId roomId,
                                       const protocol::ControlEvent& control) = 0;
};

// 镜像唯一写入接口：同一房间只有一个实现实例；编排层不得直接改 RoomRuntime::mirror。
class IRoomMirrorWriter {
public:
    virtual ~IRoomMirrorWriter() = default;

    virtual MirrorApplyResult applySnapshot(protocol::RoomId roomId,
                                            const protocol::HostPlaybackSnapshot& snapshot,
                                            protocol::MonoUs nowMonoUs) = 0;
    virtual MirrorApplyResult applyTimecode(protocol::RoomId roomId,
                                            const protocol::Timecode& timecode,
                                            protocol::MonoUs nowMonoUs) = 0;
    // 主播控制指令的镜像锚定（Play/Pause/Seek/Stop）。
    virtual void applyControl(protocol::RoomId roomId,
                              const protocol::ControlEvent& control,
                              protocol::MonoUs nowMonoUs) = 0;
    // 播完清零 + 幂等记录；不改房间相位、不发回执（回执由编排层发送）。
    virtual MirrorFinishOutcome applyFinish(protocol::RoomId roomId,
                                            const protocol::PlaybackFinished& finished,
                                            protocol::MonoUs nowMonoUs) = 0;
    // 主播离房/重新绑定时的镜像复位。
    virtual void resetForHostDeparture(protocol::RoomId roomId) = 0;
    // 新一轮 Prepare 成功后的镜像复位：锚定起点并暂停，清遥测与时间码游标。
    virtual void resetForNewRound(protocol::RoomId roomId,
                                  protocol::PositionUs startPositionUs,
                                  protocol::MonoUs nowMonoUs) = 0;
    // 时间码定时下发；force 为真时忽略间隔。
    virtual std::size_t broadcast(protocol::RoomId roomId,
                                  protocol::MonoUs nowMonoUs,
                                  bool force) = 0;
    // 控制事件下发（参数由编排层算好，这里只负责驱动出口）。
    virtual std::size_t publishControl(protocol::RoomId roomId,
                                       const protocol::ControlEvent& control) = 0;
};

class IRoomMirrorWriterProvider {
public:
    virtual ~IRoomMirrorWriterProvider() = default;
    // 未启用灰度的房间返回 nullptr，编排层自动回退旧路径。
    virtual IRoomMirrorWriter* mirrorWriter(protocol::RoomId roomId) = 0;
};

// 镜像位置只读计算：快照与引擎共用同一公式，避免两处实现漂移。
inline protocol::PositionUs mirrorPositionAt(const RoomRuntime& runtime,
                                             protocol::MonoUs nowMonoUs)
{
    if (!runtime.mirror.valid) {
        return runtime.actor->state().positionUs;
    }
    protocol::PositionUs position = runtime.mirror.positionUs;
    if (runtime.mirror.playing && nowMonoUs > runtime.mirror.anchorMonoUs) {
        const protocol::MonoUs advance = nowMonoUs - runtime.mirror.anchorMonoUs;
        const auto maximum = std::numeric_limits<protocol::PositionUs>::max();
        position = advance > maximum - position
            ? maximum
            : position + static_cast<protocol::PositionUs>(advance);
    }
    return position;
}

// 每房唯一的镜像写入实现：数据仍在 RoomRuntime::mirror，写入与下发只经此对象。
// 约束：服务端镜像只是状态机——不接解码器、不做视频显示；时间码/位置/关键帧等
// 数据一律挂在镜像状态上，只负责推进与下发。
class RoomMirrorEngine final : public IRoomMirrorWriter {
public:
    explicit RoomMirrorEngine(RoomRuntime& runtime)
        : runtime_(runtime)
    {
    }

    void setPublisher(IRoomMirrorPublisher* publisher) { publisher_ = publisher; }

    MirrorApplyResult applySnapshot(protocol::RoomId roomId,
                                    const protocol::HostPlaybackSnapshot& snapshot,
                                    protocol::MonoUs nowMonoUs) override;
    MirrorApplyResult applyTimecode(protocol::RoomId roomId,
                                    const protocol::Timecode& timecode,
                                    protocol::MonoUs nowMonoUs) override;
    void applyControl(protocol::RoomId roomId,
                      const protocol::ControlEvent& control,
                      protocol::MonoUs nowMonoUs) override;
    MirrorFinishOutcome applyFinish(protocol::RoomId roomId,
                                    const protocol::PlaybackFinished& finished,
                                    protocol::MonoUs nowMonoUs) override;
    void resetForHostDeparture(protocol::RoomId roomId) override;
    void resetForNewRound(protocol::RoomId roomId,
                          protocol::PositionUs startPositionUs,
                          protocol::MonoUs nowMonoUs) override;
    std::size_t broadcast(protocol::RoomId roomId,
                          protocol::MonoUs nowMonoUs,
                          bool force) override;
    std::size_t publishControl(protocol::RoomId roomId,
                               const protocol::ControlEvent& control) override;

    protocol::PositionUs positionAt(protocol::MonoUs nowMonoUs) const;

private:
    static void anchor(RoomRuntime& runtime,
                       protocol::PositionUs positionUs,
                       protocol::MonoUs nowMonoUs,
                       bool playing);
    static void resetTelemetry(RoomRuntime& runtime);

    RoomRuntime& runtime_;
    IRoomMirrorPublisher* publisher_ = nullptr;
};

inline protocol::PositionUs RoomMirrorEngine::positionAt(protocol::MonoUs nowMonoUs) const
{
    return mirrorPositionAt(runtime_, nowMonoUs);
}

inline void RoomMirrorEngine::anchor(RoomRuntime& runtime,
                                     protocol::PositionUs positionUs,
                                     protocol::MonoUs nowMonoUs,
                                     bool playing)
{
    runtime.mirror.valid = true;
    runtime.mirror.positionUs = positionUs;
    runtime.mirror.anchorMonoUs = nowMonoUs;
    runtime.mirror.playing = playing;
    if (playing) {
        // 重新开始播放：解除“播完归零”状态，恢复镜像下发。
        runtime.mirrorEnded = false;
    }
    // 下一拍立即广播，让分播尽快拿到纠正后的状态。
    runtime.lastMirrorBroadcastUs = 0;
}

inline void RoomMirrorEngine::resetTelemetry(RoomRuntime& runtime)
{
    runtime.mirror.lastFramePtsUs = 0;
    runtime.mirror.lastFramePresentServerUs = 0;
    runtime.mirror.presentedFrames = 0;
    runtime.mirror.droppedFrames = 0;
}

inline std::size_t RoomMirrorEngine::broadcast(protocol::RoomId roomId,
                                               protocol::MonoUs nowMonoUs,
                                               bool force)
{
    if (publisher_ == nullptr) {
        return 0;
    }
    const RoomState& state = runtime_.actor->state();
    if (state.phase != Phase::Playing && state.phase != Phase::Paused) {
        return 0;
    }
    if (runtime_.mirrorEnded) {
        // 主播已自然播完且镜像已归零：不再继续下发旧位置。
        return 0;
    }
    // 换轮必须重锚：镜像此前只在首轮建立锚点，跨轮继续按墙钟外推会下发
    // 十几到几十秒的假位置，分播按它纠偏会被直接拉到片尾。
    if (runtime_.mirror.playbackId != state.playbackId) {
        runtime_.mirror.playbackId = state.playbackId;
        runtime_.mirror.valid = false;
        runtime_.mirrorEnded = false;
        resetTelemetry(runtime_);
    }
    if (!runtime_.mirror.valid) {
        // 服务端重启后从持久化状态恢复锚点，继续自跑时间码。
        if (state.phase != Phase::Playing || !state.playing) {
            return 0;
        }
        anchor(runtime_, state.positionUs, nowMonoUs, true);
    }

    // 暂停语义优先：房间处于 Paused 时镜像一律按暂停下发，绝不因为脏锚点继续推位置。
    const bool paused = state.phase == Phase::Paused;
    const protocol::MonoUs interval = (runtime_.mirror.playing && !paused) ? 200'000 : 1'000'000;
    if (!force && runtime_.lastMirrorBroadcastUs != 0 &&
        nowMonoUs >= runtime_.lastMirrorBroadcastUs &&
        nowMonoUs - runtime_.lastMirrorBroadcastUs < interval) {
        return 0;
    }
    runtime_.lastMirrorBroadcastUs = nowMonoUs;

    protocol::Timecode timecode;
    timecode.epoch = state.epoch;
    timecode.playbackId = state.playbackId;
    timecode.sampleSeq = ++runtime_.mirrorSampleSeq;
    timecode.serverMonoUs = nowMonoUs;
    timecode.positionUs = paused ? state.positionUs : positionAt(nowMonoUs);
    timecode.playing = paused ? false : runtime_.mirror.playing;
    timecode.nextKeyframeUs = runtime_.mirror.nextKeyframeUs;
    timecode.lastFramePtsUs = runtime_.mirror.lastFramePtsUs;
    timecode.lastFramePresentServerUs = runtime_.mirror.lastFramePresentServerUs;
    timecode.presentedFrames = runtime_.mirror.presentedFrames;
    timecode.droppedFrames = runtime_.mirror.droppedFrames;
    return publisher_->publishTimecode(roomId, timecode);
}

inline std::size_t RoomMirrorEngine::publishControl(protocol::RoomId roomId,
                                                    const protocol::ControlEvent& control)
{
    return publisher_ == nullptr ? 0 : publisher_->publishControl(roomId, control);
}

inline MirrorApplyResult RoomMirrorEngine::applySnapshot(
    protocol::RoomId roomId,
    const protocol::HostPlaybackSnapshot& snapshot,
    protocol::MonoUs nowMonoUs)
{
    MirrorApplyResult result;
    const RoomState& state = runtime_.actor->state();
    if (state.phase == Phase::Idle) {
        return result;
    }
    // 跨世代/跨轮快照直接丢弃：旧轮位置会把镜像锚回旧时间点，
    // 切轮后表现为“播放中突然下发几十秒/几分钟外的位置”。
    if (snapshot.epoch != state.epoch || snapshot.playbackId != state.playbackId ||
        state.playbackId == 0) {
        return result;
    }
    // 播完后的重复终态快照直接忽略。
    if (runtime_.mirrorEnded && !snapshot.playing) {
        return result;
    }
    // 自然播完：非播放 + 位置精确为 0 + 此前镜像确实在播。
    if (!snapshot.playing && snapshot.positionUs == 0 && runtime_.mirror.valid &&
        runtime_.mirror.playing && positionAt(nowMonoUs) > 0) {
        runtime_.mirrorEnded = true;
        runtime_.mirror.valid = false;
        runtime_.mirror.positionUs = 0;
        runtime_.mirror.anchorMonoUs = nowMonoUs;
        runtime_.mirror.playing = false;
        runtime_.mirror.nextKeyframeUs = 0;
        resetTelemetry(runtime_);
        // 启发式同样写幂等记录：随后到达的显式通知只回 AlreadyCleared。
        runtime_.finish.handled = true;
        runtime_.finish.epoch = state.epoch;
        runtime_.finish.playbackId = state.playbackId;
        runtime_.finish.finishPositionUs = 0;
        runtime_.finish.serverMonoUs = nowMonoUs;
        runtime_.finish.ackPositionUs = 0;
        return result;
    }

    // 房间已暂停时，快照不得把镜像重新拉回“播放中”。
    const bool playing = snapshot.playing && state.phase != Phase::Paused;
    constexpr protocol::PositionUs kMirrorCorrectThresholdUs = 150'000;
    if (!runtime_.mirror.valid || playing != runtime_.mirror.playing) {
        anchor(runtime_, snapshot.positionUs, nowMonoUs, playing);
        result.corrected = true;
    } else {
        const protocol::PositionUs expected = positionAt(nowMonoUs);
        const protocol::PositionUs drift = snapshot.positionUs > expected
            ? snapshot.positionUs - expected
            : expected - snapshot.positionUs;
        if (drift > kMirrorCorrectThresholdUs) {
            anchor(runtime_, snapshot.positionUs, nowMonoUs, playing);
            result.corrected = true;
        }
    }
    // 快照 10Hz 到达：只更新锚点，不强制逐条转发，镜像按自身 5Hz 节拍下发。
    result.forwarded = broadcast(roomId, nowMonoUs, false);
    return result;
}

inline MirrorApplyResult RoomMirrorEngine::applyTimecode(
    protocol::RoomId roomId,
    const protocol::Timecode& timecode,
    protocol::MonoUs nowMonoUs)
{
    MirrorApplyResult result;
    const RoomState& state = runtime_.actor->state();
    if (timecode.epoch != state.epoch || timecode.playbackId != state.playbackId ||
        state.playbackId == 0) {
        return result;
    }
    const bool follow = state.syncStrictness == 0;
    const bool timecodePhase = follow
        ? (state.phase == Phase::Scheduled || state.phase == Phase::Playing ||
           state.phase == Phase::Paused || state.phase == Phase::Stopping)
        : (state.phase == Phase::Playing || state.phase == Phase::Paused);
    if (!timecodePhase) {
        return result;
    }
    if (runtime_.timecodePlaybackId != timecode.playbackId) {
        runtime_.timecodePlaybackId = timecode.playbackId;
        runtime_.timecodeSeq = 0;
        runtime_.mirrorEnded = false;
        resetTelemetry(runtime_);
    }
    if (runtime_.mirrorEnded && !timecode.playing) {
        // 播完归零后，迟到的非播放时间码不得把镜像与下发复活。
        return result;
    }
    if (timecode.sampleSeq <= runtime_.timecodeSeq) {
        result.stale = true;
        return result;
    }
    runtime_.timecodeSeq = timecode.sampleSeq;
    if (timecode.nextKeyframeUs != 0) {
        runtime_.mirror.nextKeyframeUs = timecode.nextKeyframeUs;
    }
    runtime_.mirror.lastFramePtsUs = timecode.lastFramePtsUs;
    runtime_.mirror.lastFramePresentServerUs = timecode.lastFramePresentServerUs;
    runtime_.mirror.presentedFrames = timecode.presentedFrames;
    runtime_.mirror.droppedFrames = timecode.droppedFrames;

    if (state.phase == Phase::Paused) {
        // 暂停语义只由 ControlEvent 改变：暂停期间的采样只更新遥测，
        // 不参与位置/playing 仲裁，避免迟到帧把镜像重新拉回播放并持续外推。
        return result;
    }

    constexpr protocol::PositionUs kMirrorCorrectThresholdUs = 150'000;
    if (!runtime_.mirror.valid || timecode.playing != runtime_.mirror.playing) {
        anchor(runtime_, timecode.positionUs, nowMonoUs, timecode.playing);
        result.corrected = true;
    } else {
        const protocol::PositionUs expected = positionAt(nowMonoUs);
        const protocol::PositionUs drift = timecode.positionUs > expected
            ? timecode.positionUs - expected
            : expected - timecode.positionUs;
        if (drift > kMirrorCorrectThresholdUs) {
            anchor(runtime_, timecode.positionUs, nowMonoUs, timecode.playing);
            result.corrected = true;
        }
    }
    if (result.corrected) {
        result.forwarded = broadcast(roomId, nowMonoUs, true);
    }
    return result;
}

inline void RoomMirrorEngine::applyControl(protocol::RoomId roomId,
                                           const protocol::ControlEvent& control,
                                           protocol::MonoUs nowMonoUs)
{
    (void)roomId;
    const RoomState& state = runtime_.actor->state();
    if (control.playbackId != state.playbackId) {
        return;
    }
    const protocol::PositionUs position =
        control.value == 0 && runtime_.mirror.valid
        ? positionAt(nowMonoUs)
        : static_cast<protocol::PositionUs>(control.value);
    switch (control.command) {
    case protocol::CommandType::Play:
        anchor(runtime_, position, nowMonoUs, true);
        runtime_.mirror.nextKeyframeUs = 0;
        break;
    case protocol::CommandType::Pause:
        anchor(runtime_, position, nowMonoUs, false);
        break;
    case protocol::CommandType::Seek:
        anchor(runtime_, position, nowMonoUs, runtime_.mirror.playing);
        runtime_.mirror.nextKeyframeUs = 0;
        break;
    case protocol::CommandType::Stop:
        runtime_.mirror.valid = false;
        runtime_.mirror.nextKeyframeUs = 0;
        resetTelemetry(runtime_);
        break;
    default:
        break;
    }
}

inline MirrorFinishOutcome RoomMirrorEngine::applyFinish(
    protocol::RoomId roomId,
    const protocol::PlaybackFinished& finished,
    protocol::MonoUs nowMonoUs)
{
    (void)roomId;
    MirrorFinishOutcome outcome;
    const RoomState& state = runtime_.actor->state();

    // 非当前轮：不改镜像。
    if (finished.playbackId == 0 || finished.epoch != state.epoch ||
        finished.playbackId != state.playbackId) {
        outcome.result = MirrorFinishOutcome::Result::StaleRound;
        outcome.mirrorPositionUs = positionAt(nowMonoUs);
        return outcome;
    }
    // 处理中：单事件线程下不可重入，防御性处理为不改镜像。
    if (runtime_.finish.inProgress) {
        outcome.result = runtime_.finish.handled
            ? MirrorFinishOutcome::Result::AlreadyCleared
            : MirrorFinishOutcome::Result::StaleRound;
        outcome.mirrorPositionUs = runtime_.finish.handled
            ? runtime_.finish.ackPositionUs
            : positionAt(nowMonoUs);
        return outcome;
    }
    // 已处理（本通知或快照启发式先行）：只回放同一份结果。
    if (runtime_.finish.handled && runtime_.finish.epoch == finished.epoch &&
        runtime_.finish.playbackId == finished.playbackId) {
        outcome.result = MirrorFinishOutcome::Result::AlreadyCleared;
        outcome.mirrorPositionUs = runtime_.finish.ackPositionUs;
        return outcome;
    }

    runtime_.finish.inProgress = true;
    runtime_.mirrorEnded = true;
    runtime_.mirror.valid = false;
    runtime_.mirror.positionUs = 0;
    runtime_.mirror.anchorMonoUs = nowMonoUs;
    runtime_.mirror.playing = false;
    runtime_.mirror.nextKeyframeUs = 0;
    resetTelemetry(runtime_);

    runtime_.finish.handled = true;
    runtime_.finish.epoch = finished.epoch;
    runtime_.finish.playbackId = finished.playbackId;
    runtime_.finish.finishPositionUs = finished.finishPositionUs;
    runtime_.finish.serverMonoUs = nowMonoUs;
    runtime_.finish.ackPositionUs = 0;
    runtime_.finish.inProgress = false;

    outcome.result = MirrorFinishOutcome::Result::Cleared;
    outcome.mirrorPositionUs = 0;
    return outcome;
}

inline void RoomMirrorEngine::resetForHostDeparture(protocol::RoomId roomId)
{
    (void)roomId;
    runtime_.mirror.valid = false;
    runtime_.mirrorEnded = false;
    runtime_.hasSnapshot = false;
    runtime_.finish = RoomRuntime::FinishRecord{};
}

inline void RoomMirrorEngine::resetForNewRound(protocol::RoomId roomId,
                                               protocol::PositionUs startPositionUs,
                                               protocol::MonoUs nowMonoUs)
{
    (void)roomId;
    // 与旧路径逐项一致：锚定起点并暂停、清遥测、清时间码/采样游标。
    anchor(runtime_, startPositionUs, nowMonoUs, false);
    resetTelemetry(runtime_);
    runtime_.timecodePlaybackId = 0;
    runtime_.timecodeSeq = 0;
    runtime_.mirrorSampleSeq = 0;
}

} // namespace syncplayer::servercatalog
