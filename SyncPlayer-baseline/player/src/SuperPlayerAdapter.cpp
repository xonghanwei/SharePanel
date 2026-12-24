#include "syncplayer/player/SuperPlayerAdapter.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

namespace syncplayer::player {
namespace {

protocol::MonoUs defaultClock()
{
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

protocol::PositionUs clampPosition(protocol::PositionUs positionUs,
                                   protocol::PositionUs durationUs) noexcept
{
    if (durationUs > 0 && positionUs > durationUs) {
        return durationUs;
    }
    return positionUs;
}

// 起播打开/解码耗时补偿门限：小于该值不推进时钟，避免无意义抖动。
constexpr protocol::MonoUs kStartNudgeMinUs = 10'000;

} // namespace

const char* engineStateName(EngineState state) noexcept
{
    switch (state) {
    case EngineState::Idle:
        return "Idle";
    case EngineState::Preparing:
        return "Preparing";
    case EngineState::Ready:
        return "Ready";
    case EngineState::Playing:
        return "Playing";
    case EngineState::Paused:
        return "Paused";
    case EngineState::Stopped:
        return "Stopped";
    case EngineState::Error:
        return "Error";
    }
    return "Unknown";
}

SuperPlayerAdapter::SuperPlayerAdapter(IPlayerEngine& engine,
                                       AdapterClockFn localClock,
                                       AdapterClockFn hostClock,
                                       SuperPlayerAdapterConfig config)
    : engine_(engine)
    , localClock_(std::move(localClock))
    , hostClock_(std::move(hostClock))
    , config_(config)
{
    if (!localClock_) {
        localClock_ = defaultClock;
    }
    if (!hostClock_) {
        hostClock_ = localClock_;
    }
    engine_.setListener(this);
}

SuperPlayerAdapter::~SuperPlayerAdapter()
{
    engine_.setListener(nullptr);
}

void SuperPlayerAdapter::setListener(sdk::IPlayerPortListener* listener)
{
    listener_ = listener;
}

bool SuperPlayerAdapter::prepare(const std::string& materialPath,
                                 protocol::PositionUs startPositionUs)
{
    lastError_.clear();
    errorNotified_ = false;
    prepared_ = false;
    started_ = false;
    stopping_ = false;
    firstFrameReady_ = false;
    startPending_ = false;
    deferredStart_ = false;

    prepareDeadlineActive_ = true;
    prepareDeadlineUs_ = nowLocal() + config_.prepareTimeoutUs;

    notifyState(sdk::PlayerPortState::Preparing, engine_.status().positionUs);

    if (!engine_.open(materialPath, startPositionUs)) {
        fail("player open failed");
        return false;
    }
    // open 会同步探测大文件并可能阻塞较久，预热超时从 open 返回后重新计时。
    prepareDeadlineUs_ = nowLocal() + config_.prepareTimeoutUs;
    return true;
}

bool SuperPlayerAdapter::start(protocol::PositionUs positionUs,
                               protocol::MonoUs startAtServerMonoUs)
{
    if (stopping_ || state_ == sdk::PlayerPortState::Error) {
        return false;
    }
    if (!prepared_) {
        // Scheduled 可能早于引擎 Ready 到达（自动起播/短预热时常见）：
        // 先暂存，等 Ready 后按原定位置与时刻起播，不能直接丢弃。
        deferredStart_ = true;
        deferredStartPositionUs_ = positionUs;
        deferredStartAtUs_ = startAtServerMonoUs;
        return true;
    }
    startPending_ = false;

    const protocol::MonoUs hostNow = nowHost();
    const protocol::MonoUs startAt =
        startAtServerMonoUs == 0 ? hostNow : startAtServerMonoUs;

    if (startAt > hostNow) {
        startPending_ = true;
        startAtServerMonoUs_ = startAt;
        startPositionUs_ = positionUs;
        return true;
    }

    return beginStart(compensatePosition(positionUs, hostNow - startAt));
}

bool SuperPlayerAdapter::pause()
{
    if (deferredStart_) {
        // 预热期间的预约起播被用户叫停：直接作废。
        deferredStart_ = false;
        return true;
    }
    if (startPending_) {
        // 预约尚未到点：取消预约，保持在 Ready。
        startPending_ = false;
        return true;
    }
    if (!prepared_ || stopping_) {
        return false;
    }
    if (!engine_.pause()) {
        return false;
    }
    if (started_) {
        notifyState(sdk::PlayerPortState::Paused, engine_.status().positionUs);
    }
    return true;
}

bool SuperPlayerAdapter::resume()
{
    if (startPending_) {
        return true;
    }
    if (!prepared_ || stopping_) {
        return false;
    }
    if (!engine_.play()) {
        return false;
    }
    started_ = true;
    notifyState(sdk::PlayerPortState::Playing, engine_.status().positionUs);
    return true;
}

bool SuperPlayerAdapter::seek(protocol::PositionUs positionUs)
{
    if (stopping_ || state_ == sdk::PlayerPortState::Error) {
        return false;
    }
    if (!prepared_ && !startPending_) {
        return false;
    }

    const protocol::PositionUs target =
        clampPosition(positionUs, engine_.status().durationUs);
    if (startPending_) {
        startPositionUs_ = target;
    }
    return engine_.seek(target);
}

bool SuperPlayerAdapter::seekExact(protocol::PositionUs positionUs)
{
    if (stopping_ || state_ == sdk::PlayerPortState::Error) {
        return false;
    }
    if (!prepared_ && !startPending_) {
        return false;
    }
    const protocol::PositionUs target =
        clampPosition(positionUs, engine_.status().durationUs);
    if (startPending_) {
        startPositionUs_ = target;
    }
    return engine_.seekExact(target);
}

bool SuperPlayerAdapter::stepFrameForward()
{
    // 逐帧只在暂停态可用；未就绪/停止中/出错一律拒绝。
    if (stopping_ || state_ != sdk::PlayerPortState::Paused || !prepared_) {
        return false;
    }
    return engine_.stepFrameForward();
}

bool SuperPlayerAdapter::stepFrameBackward()
{
    if (stopping_ || state_ != sdk::PlayerPortState::Paused || !prepared_) {
        return false;
    }
    return engine_.stepFrameBackward();
}

bool SuperPlayerAdapter::nudgeClock(std::int64_t deltaUs)
{
    if (state_ != sdk::PlayerPortState::Playing || stopping_) {
        return false;
    }
    return engine_.nudgeClock(deltaUs);
}

bool SuperPlayerAdapter::stop()
{
    startPending_ = false;
    deferredStart_ = false;
    prepareDeadlineActive_ = false;
    stopping_ = true;
    if (!engine_.stop()) {
        stopping_ = false;
        return false;
    }
    // 轮播切换时服务端 Stop 后马上 Prepare 下一项：保留末帧冻结显示，
    // 避免“清屏黑屏 1~2 秒”；真正停止/退房/错误路径仍清黑待机。
    if (!holdLastFrame_) {
        engine_.clearFrame();
    }
    return true;
}

void SuperPlayerAdapter::holdLastFrame(bool on)
{
    holdLastFrame_ = on;
    engine_.holdLastFrame(on);
    // 通知 UI 侧渲染器：hold=1 固化末帧快照，hold=0 释放；用于 dmabuf/D3D11 直绘面。
    if (holdFrameHandler_) {
        holdFrameHandler_(on);
    }
}

void SuperPlayerAdapter::setHoldFrameHandler(HoldFrameHandler handler)
{
    holdFrameHandler_ = std::move(handler);
}

bool SuperPlayerAdapter::preload(const std::string& materialPath,
                                 protocol::PositionUs startPositionUs)
{
    if (stopping_ || state_ == sdk::PlayerPortState::Error) {
        return false;
    }
    return engine_.preload(materialPath, startPositionUs);
}

bool SuperPlayerAdapter::setMuted(bool muted)
{
    return engine_.setMuted(muted);
}

bool SuperPlayerAdapter::setVolume(std::uint8_t volume)
{
    return engine_.setVolume(std::min(volume, protocol::kMaxVolume));
}

bool SuperPlayerAdapter::setRate(double rate)
{
    return engine_.setRate(rate);
}

sdk::PlayerPortStatus SuperPlayerAdapter::status() const
{
    const EngineStatus engineStatus = engine_.status();

    sdk::PlayerPortStatus status;
    status.state = state_;
    if (engineStatus.state == EngineState::Error) {
        status.state = sdk::PlayerPortState::Error;
    } else if (engineStatus.state == EngineState::Playing && started_ && !stopping_) {
        status.state = sdk::PlayerPortState::Playing;
    }
    status.positionUs = engineStatus.positionUs;
    status.durationUs = engineStatus.durationUs;
    status.firstFrameReady = engineStatus.firstFrameReady || firstFrameReady_;
    status.audioAvailable =
        !engineStatus.hasAudioTrack || engineStatus.audioOutputOpen;
    status.clockQualityOk = engineStatus.clockQualityOk && status.firstFrameReady;
    status.lastFramePtsUs = engineStatus.lastFramePtsUs;
    status.lastFramePresentUs = engineStatus.lastFramePresentUs;
    status.presentedFrames = engineStatus.presentedFrames;
    status.droppedFrames = engineStatus.droppedFrames;
    return status;
}

protocol::PositionUs SuperPlayerAdapter::nextKeyframeUs(
    protocol::PositionUs positionUs) const
{
    return engine_.nextKeyframeUs(positionUs);
}

void SuperPlayerAdapter::tick()
{
    if (prepareDeadlineActive_ && nowLocal() >= prepareDeadlineUs_ && !prepared_) {
        fail("player prepare timeout");
        return;
    }

    if (!startPending_) {
        return;
    }

    const protocol::MonoUs hostNow = nowHost();
    if (hostNow < startAtServerMonoUs_) {
        return;
    }
    beginStart(compensatePosition(startPositionUs_, hostNow - startAtServerMonoUs_));
}

void SuperPlayerAdapter::onEngineStateChanged(EngineState state,
                                              protocol::PositionUs positionUs)
{
    switch (state) {
    case EngineState::Idle:
        if (state_ != sdk::PlayerPortState::Idle) {
            notifyState(sdk::PlayerPortState::Idle, positionUs);
        }
        break;
    case EngineState::Preparing:
        notifyState(sdk::PlayerPortState::Preparing, positionUs);
        break;
    case EngineState::Ready:
        evaluateReady();
        break;
    case EngineState::Playing:
        prepared_ = true;
        started_ = true;
        stopping_ = false;
        prepareDeadlineActive_ = false;
        notifyState(sdk::PlayerPortState::Playing, positionUs);
        break;
    case EngineState::Paused:
        if (started_) {
            notifyState(sdk::PlayerPortState::Paused, positionUs);
        } else {
            evaluateReady();
        }
        break;
    case EngineState::Stopped:
        prepared_ = false;
        started_ = false;
        stopping_ = false;
        startPending_ = false;
        prepareDeadlineActive_ = false;
        notifyState(sdk::PlayerPortState::Stopped, positionUs);
        break;
    case EngineState::Error:
        if (!errorNotified_) {
            fail("player engine error");
        }
        break;
    }
}

void SuperPlayerAdapter::onEngineFirstFrame()
{
    firstFrameReady_ = true;
    evaluateReady();
}

void SuperPlayerAdapter::onEngineError(const std::string& message)
{
    fail(message.empty() ? "player error" : message);
}

protocol::MonoUs SuperPlayerAdapter::nowLocal() const
{
    return localClock_();
}

protocol::MonoUs SuperPlayerAdapter::nowHost() const
{
    return hostClock_();
}

void SuperPlayerAdapter::notifyState(sdk::PlayerPortState state,
                                     protocol::PositionUs positionUs)
{
    if (state_ == state) {
        return;
    }
    state_ = state;
    if (listener_ != nullptr) {
        listener_->onPlayerStateChanged(state, positionUs);
    }
}

void SuperPlayerAdapter::evaluateReady()
{
    if (state_ == sdk::PlayerPortState::Error) {
        return;
    }

    const EngineStatus engineStatus = engine_.status();
    const bool audioReady =
        !engineStatus.hasAudioTrack || engineStatus.audioOutputOpen;
    // 方案 B：加载完成即就绪，不等首帧（界面保持黑屏），也不再触发预热超时。
    if (!engineStatus.firstFrameReady) {
        // [2026-11-30 Ready 口径] 素材加载完成即 Ready；音频输出/首帧/时钟不参与门控。
        // [备份前原文] if (engineStatus.state != EngineState::Ready || !audioReady) {
        if (engineStatus.state != EngineState::Ready) {
            if (state_ == sdk::PlayerPortState::Idle) {
                notifyState(sdk::PlayerPortState::Preparing, engineStatus.positionUs);
            }
            return;
        }
        prepared_ = true;
        prepareDeadlineActive_ = false;
        notifyState(sdk::PlayerPortState::Ready, engineStatus.positionUs);
        if (deferredStart_) {
            const protocol::PositionUs positionUs = deferredStartPositionUs_;
            const protocol::MonoUs startAt = deferredStartAtUs_;
            deferredStart_ = false;
            (void)start(positionUs, startAt);
        }
        return;
    }
    if (!audioReady || !engineStatus.clockQualityOk) {
        if (state_ == sdk::PlayerPortState::Idle) {
            notifyState(sdk::PlayerPortState::Preparing, engineStatus.positionUs);
        }
        return;
    }
    if (engineStatus.state != EngineState::Ready &&
        engineStatus.state != EngineState::Paused) {
        return;
    }

    prepared_ = true;
    firstFrameReady_ = true;
    prepareDeadlineActive_ = false;
    notifyState(sdk::PlayerPortState::Ready, engineStatus.positionUs);
    // 预热期间收到过 Scheduled：现在补执行，避免停在首帧。
    if (deferredStart_) {
        const protocol::PositionUs positionUs = deferredStartPositionUs_;
        const protocol::MonoUs startAt = deferredStartAtUs_;
        deferredStart_ = false;
        (void)start(positionUs, startAt);
    }
}

bool SuperPlayerAdapter::beginStart(protocol::PositionUs targetPositionUs)
{
    startPending_ = false;

    const EngineStatus engineStatus = engine_.status();
    const protocol::PositionUs target =
        clampPosition(targetPositionUs, engineStatus.durationUs);
    const protocol::MonoUs entryNow = nowHost();
    // [2026-11-30 起播定位] 文档 §5.2/§10.3 禁止按容差跳过 seek，起播一律定位到目标。
    // [备份前原文] const protocol::PositionUs gap = target > engineStatus.positionUs
    // [备份前原文]                                      ? target - engineStatus.positionUs
    // [备份前原文]                                      : engineStatus.positionUs - target;
    // [备份前原文] // 预热已把解码位置推进到目标点；相差在容差内时不要再 seek，否则
    // [备份前原文] // av_seek_frame(BACKWARD) 会回退到上一个关键帧，起播画面比主播慢一个 GOP。
    // [备份前原文] constexpr protocol::PositionUs kStartSeekToleranceUs = 200'000;
    // [备份前原文] if (gap > kStartSeekToleranceUs && !engine_.seek(target)) {
    if (!engine_.seek(target)) {
        fail("player seek failed");
        return false;
    }
    // 定点起播：target 是“此刻应处的内容位置”，由调用方按流逝时间前推；
    // 引擎据此把主时钟锚在 target，起播略晚时首帧直接跳到目标帧并回到计划节拍。
    if (!engine_.playAt(target)) {
        fail("player play failed");
        return false;
    }
    // 起播同步补偿：预热方案 B 在 playAt 内才首次打开/解码，阻塞期间流逝的时间
    // 未计入 target；不补偿会让晚起播的一端整体落后（两端差随打开耗时的差值波动）。
    // 这里按 beginStart 内的真实耗时推进主时钟，内容位置回到服务端 startAt 时间轴。
    const protocol::MonoUs spentUs = nowHost() - entryNow;
    if (spentUs >= kStartNudgeMinUs) {
        (void)engine_.nudgeClock(static_cast<std::int64_t>(spentUs));
    }

    prepared_ = true;
    started_ = true;
    stopping_ = false;
    prepareDeadlineActive_ = false;
    const protocol::PositionUs startedPosition = spentUs >= kStartNudgeMinUs
        ? clampPosition(target + spentUs, engineStatus.durationUs)
        : target;
    notifyState(sdk::PlayerPortState::Playing, startedPosition);
    return true;
}

void SuperPlayerAdapter::fail(const std::string& message)
{
    if (errorNotified_) {
        return;
    }
    errorNotified_ = true;
    lastError_ = message;
    prepared_ = false;
    started_ = false;
    stopping_ = false;
    startPending_ = false;
    prepareDeadlineActive_ = false;

    notifyState(sdk::PlayerPortState::Error, engine_.status().positionUs);
    if (listener_ != nullptr) {
        listener_->onPlayerError(lastError_);
    }
}

protocol::PositionUs SuperPlayerAdapter::compensatePosition(
    protocol::PositionUs positionUs,
    protocol::MonoUs elapsedUs) const
{
    if (elapsedUs == 0) {
        return clampPosition(positionUs, engine_.status().durationUs);
    }
    const auto elapsed = static_cast<protocol::PositionUs>(elapsedUs);
    const auto maximum = std::numeric_limits<protocol::PositionUs>::max();
    if (elapsed > maximum - positionUs) {
        return clampPosition(maximum, engine_.status().durationUs);
    }
    return clampPosition(positionUs + elapsed, engine_.status().durationUs);
}

} // namespace syncplayer::player
