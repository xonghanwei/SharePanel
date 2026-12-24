#include "syncplayer/player/SuperPlayerEngine.h"

#include <QObject>
#include <QSize>
#include <QString>
#include <QTimer>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "GlobalClockWallClock.h"
#include "logger.h"
#include "mediacontainer.h"
#include "mediasource.h"
#include "syncplayer/sdk/FeatureGates.h"
#include "videoframe.h"

namespace syncplayer::player {
namespace {

// 预热停滞兜底：音频设备异常时解码线程可能长时间拿不到音频时钟，
// 只重开一次同素材即可恢复（日志已验证），避免整个房间卡在 Ready 屏障。
// 2K 素材热定位后需要从关键帧补齐解码，软件/硬件解码都可能超过 2 秒，
// 预热超时放宽到 8 秒，避免“超时->重开->再超时”的死循环。
constexpr protocol::MonoUs kPrepareStallRetryUs = 8'000'000;
constexpr int kPrepareMaxRetries = 1;
// 预热实例从打开到解出首帧的最长等待：超时释放实例，退回普通打开路径。
constexpr protocol::MonoUs kStandbyPrimeTimeoutUs = 5'000'000;
// 预热实例的激活容差：与请求起播点相差超过该值就不复用，退回普通打开。
constexpr protocol::PositionUs kStandbyActivateToleranceUs = 250'000;

protocol::MonoUs steadyNowUs() noexcept
{
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

protocol::PositionUs toMicroseconds(double seconds) noexcept
{
    if (seconds <= 0.0) {
        return 0;
    }
    return static_cast<protocol::PositionUs>(std::llround(seconds * 1'000'000.0));
}

double toSeconds(protocol::PositionUs microseconds) noexcept
{
    return static_cast<double>(microseconds) / 1'000'000.0;
}

} // namespace

struct SuperPlayerEngine::Impl {
    // 组合根持有的时间源：所有播放器共用同一份墙钟，播放器自身不再取全局单例。
    GlobalClockWallClock wallClock;

    Impl()
    {
        pollTimer = new QTimer(&context);
        pollTimer->setInterval(20);
        QObject::connect(pollTimer, &QTimer::timeout, &context, [this] { poll(); });

        standbyTimer = new QTimer(&context);
        standbyTimer->setInterval(15);
        QObject::connect(standbyTimer, &QTimer::timeout, &context,
                         [this] { pollStandby(); });

        // 切换后旧实例延迟回收：音频/解码线程退栈需要时间，立即析构会踩到
        // 仍在收尾的渲染线程（Windows 上表现为切换瞬间 0xc0000005）。
        retireTimer = new QTimer(&context);
        retireTimer->setSingleShot(true);
        retireTimer->setInterval(1500);
        QObject::connect(retireTimer, &QTimer::timeout, &context, [this] {
            retiring.reset();
        });

        player = createPlayer(QStringLiteral("播放器"));
    }

    ~Impl()
    {
        listener = nullptr;
        frameCallback = nullptr;
        pollTimer->stop();
        standbyTimer->stop();
        retireTimer->stop();
        dropStandby();
        retiring.reset();
        player->stop();
        player.reset();
    }

    std::unique_ptr<MediaContainer> createPlayer(const QString& id)
    {
        auto mp = std::make_unique<MediaContainer>(wallClock);
        mp->setPlayerId(id);
        mp->setGpuOutputEnabled(gpuEnabled);
        if (!outputBox.isEmpty()) {
            mp->setOutputBox(outputBox);
        }
        mp->setVolume(volume);
        mp->setMuted(muted);
        bindPlayer(mp.get());
        return mp;
    }

    // 每个实例（活动/预热/退役）都是一套“MediaContainer 门面 + 自持的 PlayerPlaybackCore”，
    // 下方连接即该实例的渲染出口：只有当前活动实例的帧/清屏会转发给显示层。
    // 只有当前活动实例的信号才进入引擎状态机；预热实例的帧/状态/错误一律忽略。
    void bindPlayer(MediaContainer* mp)
    {
        QObject::connect(mp, &MediaContainer::stateChanged, &context,
                         [this, mp](int playerState) {
                             if (mp != player.get()) {
                                 return;
                             }
                             handleState(playerState);
                         });
        QObject::connect(mp, &MediaContainer::errorOccurred, &context,
                         [this, mp](const QString& message) {
                             if (mp == player.get()) {
                                 fail(message.toStdString());
                                 return;
                             }
                             // 预热实例失败：释放即可，不影响当前播放。
                             spWarn(QStringLiteral("Media"),
                                    QStringLiteral("预热实例出错，放弃预热: %1").arg(message),
                                    QStringLiteral("预热"));
                             if (mp == standby.get()) {
                                 standbyTimer->stop();
                                 standby->stop();
                                 standby.reset();
                                 standbyPath.clear();
                                 standbyPrimed = false;
                             }
                         });
        QObject::connect(mp, &MediaContainer::framePresented, &context,
                         [this, mp](const VideoFrame& frame) {
                             if (mp != player.get()) {
                                 return;
                             }
                             if ((frame.image.isNull() && frame.yuvFrame == nullptr) ||
                                 !frameCallback) {
                                 return;
                             }
                             frameCallback(frame);
                         });
        // 停止/播放结束清屏：把空帧转发给 UI，丢弃当前画面。
        // 轮播切换保留末帧期间忽略空帧，避免任何遗漏的清屏路径把画面打黑。
        QObject::connect(mp, &MediaContainer::frameCleared, &context, [this, mp] {
            if (mp != player.get() || !frameCallback) {
                return;
            }
            if (holdFrame) {
                spInfo(QStringLiteral("Ui"),
                       QStringLiteral("收到空帧，hold=1 忽略（切换保留末帧）"),
                       QStringLiteral("播放器"));
                return;
            }
            frameCallback(VideoFrame());
        });
    }

    void setState(EngineState next)
    {
        if (state == next) {
            return;
        }
        state = next;
        if (listener != nullptr) {
            listener->onEngineStateChanged(state, status().positionUs);
        }
    }

    void fail(const std::string& message)
    {
        if (errorEmitted) {
            return;
        }
        errorEmitted = true;
        pollTimer->stop();
        firstFrame = false;
        clockQualityOk = false;
        if (listener != nullptr) {
            listener->onEngineError(message.empty() ? "player error" : message);
        }
        setState(EngineState::Error);
    }

    // 预热下一条素材：用空闲实例提前打开、定位并解出首帧。
    // 不打开音频设备（避免抢占声卡），激活时再 openAudio。
    bool preload(const std::string& materialPath, protocol::PositionUs startPositionUs)
    {
        if (materialPath.empty()) {
            return false;
        }
        if (!sdk::gates::allow(sdk::gates::Gate::StandbyPreload,
                               "预热下一条素材",
                               materialPath)) {
            return false;
        }
        if (standby && standbyPath == materialPath) {
            return true;
        }
        if (player && player->mediaSource().path == QString::fromStdString(materialPath)) {
            return false;   // 正在播的就是这条，无需预热
        }
        dropStandby();

        const MediaSource src = MediaSource::fromFile(QString::fromStdString(materialPath));
        if (!src.isValid() || src.type == MediaSourceType::Image) {
            return false;
        }
        auto mp = createPlayer(QStringLiteral("预热"));
        if (!mp->open(src, /*withAudio=*/false)) {
            mp->close();
            return false;
        }

        standby = std::move(mp);
        standbyPath = materialPath;
        standbyPositionUs = startPositionUs;
        standbyPrimed = false;
        standbyStartUs = steadyNowUs();
        standby->play();
        if (startPositionUs > 0) {
            standby->seek(toSeconds(startPositionUs));
        }
        standbyTimer->start();
        spInfo(QStringLiteral("Media"),
               QStringLiteral("预热下一条素材: %1").arg(src.displayName),
               QStringLiteral("预热"));
        return true;
    }

    void pollStandby()
    {
        if (!standby) {
            standbyTimer->stop();
            return;
        }
        if (standby->presentedFrames() > 0) {
            standby->pause();
            standbyPrimed = true;
            standbyTimer->stop();
            spInfo(QStringLiteral("Media"),
                   QStringLiteral("预热就绪: %1（首帧 %2s，耗时 %3 ms）")
                       .arg(standby->mediaSource().displayName)
                       .arg(standby->lastFrame().pts, 0, 'f', 3)
                       .arg((steadyNowUs() - standbyStartUs) / 1000),
                   QStringLiteral("预热"));
            return;
        }
        if (standbyStartUs != 0 && steadyNowUs() - standbyStartUs > kStandbyPrimeTimeoutUs) {
            spWarn(QStringLiteral("Media"),
                   QStringLiteral("预热超时，放弃预热实例: %1")
                       .arg(standby->mediaSource().displayName),
                   QStringLiteral("预热"));
            dropStandby();
        }
    }

    void dropStandby()
    {
        standbyTimer->stop();
        if (!standby) {
            standbyPath.clear();
            standbyPrimed = false;
            return;
        }
        standby->stop();
        standby->close();
        standby.reset();
        standbyPath.clear();
        standbyPrimed = false;
    }

    // 切换到预热实例：旧实例停掉并释放（音频/解码会话），新实例立即可用。
    bool activateStandby(const std::string& materialPath,
                         protocol::PositionUs startPositionUs)
    {
        if (!standby || !standbyPrimed || standbyPath != materialPath) {
            return false;
        }
        const protocol::PositionUs drift =
            startPositionUs > standbyPositionUs
                ? startPositionUs - standbyPositionUs
                : standbyPositionUs - startPositionUs;
        if (drift > kStandbyActivateToleranceUs) {
            return false;
        }

        standbyTimer->stop();
        std::unique_ptr<MediaContainer> fresh = std::move(standby);
        // 旧实例先释放音频设备与解码会话，再激活新实例（避免两个实例同时占声卡）。
        std::unique_ptr<MediaContainer> retired = std::move(player);
        if (retired) {
            retired->stop();
            retired->close();
            // 线程收尾完成后再析构，避免切换瞬间崩溃。
            retiring.reset();
            retiring = std::move(retired);
            retireTimer->start();
        }
        player = std::move(fresh);
        player->setPlayerId(QStringLiteral("播放器"));
        // 预热时未占声卡：现在才打开音频输出。
        if (player->hasAudioTrack() && !player->hasAudio()) {
            if (!player->openAudio()) {
                spWarn(QStringLiteral("Media"),
                       QStringLiteral("切换后音频输出打开失败，按无音频继续"),
                       QStringLiteral("播放器"));
            }
        }

        source = player->mediaSource();
        durationUs = toMicroseconds(player->duration());
        hasAudioTrack = player->hasAudio();
        startPositionUs_ = startPositionUs;
        opening = false;
        errorEmitted = false;
        firstFrame = true;
        clockQualityOk = true;
        seekIssued = false;
        seekVerified = true;
        seekFrameBase = 0;
        seekIssuedUs = 0;
        prepareRetries = 0;
        prepareStartUs = 0;
        standbyPath.clear();
        standbyPrimed = false;
        standbyPositionUs = 0;

        // 输出切换：直接上屏预热实例已解出的首帧，切换过程不出现黑屏。
        const VideoFrame frame = player->lastFrame();
        if ((!frame.image.isNull() || frame.yuvFrame != nullptr) && frameCallback) {
            frameCallback(frame);
        }
        if (listener != nullptr) {
            listener->onEngineFirstFrame();
        }
        setState(EngineState::Ready);
        spInfo(QStringLiteral("Media"),
               QStringLiteral("切换完成（预热实例）: %1（位置 %2s）")
                   .arg(source.displayName)
                   .arg(player->position(), 0, 'f', 3),
               QStringLiteral("播放器"));
        if (activePlayerChanged) {
            activePlayerChanged();
        }
        return true;
    }

    bool preparePolling(protocol::PositionUs startPositionUs)
    {
        if (state != EngineState::Preparing) {
            return false;
        }
        if (!firstFrame) {
            if (player->presentedFrames() <= 0) {
                return false;
            }
            firstFrame = true;
            if (listener != nullptr) {
                listener->onEngineFirstFrame();
            }
        }
        if (hasAudioTrack) {
            if (!player->hasAudio()) {
                fail("audio output unavailable");
                return false;
            }
            // 中途加入（起始位置明显大于 0）不等待音频时钟就绪：实测会多等约 600ms，
            // 先用墙钟起播出画，音频就位后自动接管时钟。
            if (startPositionUs <= 200'000 && !player->audioClockAvailable()) {
                return false;
            }
        }

        // 预热完成：暂停并归位到请求的起播位置，等待 Scheduled。
        // 只有明显偏离 0 的中途加入才等待“定位后的新帧”，普通起播保持快速路径。
        if (!seekVerified) {
            if (!seekIssued) {
                player->pause();
                const double current = player->position();
                const double target = toSeconds(startPositionUs);
                // 预热首帧已呈现时播放时钟只前进了约 0.1s：起点附近再定位会触发
                // av_seek_frame(BACKWARD) 回到关键帧重新解码，切换素材时白等多帧。
                // 目标 250ms 以内视为已就位，剩余偏差由起播时的定点锚定吸收。
                if (std::fabs(current - target) <= 0.25) {
                    seekVerified = true;
                } else {
                    seekFrameBase = player->presentedFrames();
                    player->seek(target);
                    seekIssued = true;
                    seekIssuedUs = steadyNowUs();
                    if (startPositionUs > 200'000) {
                        return false;   // 下一轮 poll 确认定位后的画面已渲染
                    }
                    seekVerified = true;
                }
            } else {
                const bool frameAdvanced = player->presentedFrames() > seekFrameBase;
                const protocol::PositionUs position = toMicroseconds(player->position());
                const protocol::PositionUs gap =
                    position > startPositionUs ? position - startPositionUs
                                               : startPositionUs - position;
                if (frameAdvanced || gap <= 200'000) {
                    seekVerified = true;
                } else if (steadyNowUs() - seekIssuedUs < 1'500'000) {
                    return false;
                } else {
                    // 定位超时：按当前实际位置宣告 Ready，避免中途加入一直黑屏。
                    seekVerified = true;
                }
            }
        }
        clockQualityOk = true;
        setState(EngineState::Ready);
        pollTimer->stop();
        return true;
    }

    void poll()
    {
        if (state != EngineState::Preparing) {
            pollTimer->stop();
            return;
        }
        if (preparePolling(startPositionUs_)) {
            return;
        }
        const protocol::MonoUs now = steadyNowUs();
        if (prepareStartUs == 0 || now < prepareStartUs ||
            now - prepareStartUs < kPrepareStallRetryUs) {
            return;
        }
        if (prepareRetries < kPrepareMaxRetries) {
            ++prepareRetries;
            spWarn(QStringLiteral("Media"),
                   QStringLiteral("预热超时 %1 ms（首帧=%2，音频输出=%3，音频时钟=%4），重开素材重试")
                       .arg((now - prepareStartUs) / 1000)
                       .arg(firstFrame ? QStringLiteral("是") : QStringLiteral("否"))
                       .arg(player->hasAudio() ? QStringLiteral("已打开") : QStringLiteral("未打开"))
                       .arg(player->audioClockAvailable() ? QStringLiteral("可用")
                                                          : QStringLiteral("不可用")));
            reopenSource();
            return;
        }
        fail("player prepare stalled");
    }

    // 用同一素材原地重开：复位引擎内部状态后重新 open + play，保持 Preparing。
    void reopenSource()
    {
        if (source.type == MediaSourceType::Image || source.path.isEmpty()) {
            fail("player prepare stalled");
            return;
        }
        if (!sdk::gates::allow(sdk::gates::Gate::FrozenRecoveryReopen,
                               "prepare 停滞重开解码器并起播",
                               source.displayName.toStdString())) {
            return;
        }
        opening = true;
        errorEmitted = false;
        firstFrame = false;
        clockQualityOk = false;
        hasAudioTrack = false;
        durationUs = 0;
        seekIssued = false;
        seekVerified = false;
        seekFrameBase = 0;
        seekIssuedUs = 0;
        player->stop();
        if (!player->open(source)) {
            opening = false;
            fail("player open failed");
            return;
        }
        durationUs = toMicroseconds(player->duration());
        hasAudioTrack = player->hasAudioTrack();
        if (hasAudioTrack && !player->hasAudio()) {
            opening = false;
            fail("audio output unavailable");
            return;
        }
        opening = false;
        player->play();
        if (startPositionUs_ > 0) {
            player->seek(toSeconds(startPositionUs_));
        }
        prepareStartUs = steadyNowUs();
        pollTimer->start();
    }

    void handleState(int playerState)
    {
        switch (playerState) {
        case MediaContainer::Playing:
            if (opening || state == EngineState::Preparing ||
                state == EngineState::Error) {
                return;
            }
            setState(EngineState::Playing);
            break;
        case MediaContainer::Paused:
            if (opening || state == EngineState::Preparing ||
                state == EngineState::Error) {
                return;
            }
            setState(EngineState::Paused);
            break;
        case MediaContainer::Stopped:
            if (opening || state == EngineState::Preparing ||
                state == EngineState::Error) {
                return;
            }
            setState(EngineState::Stopped);
            break;
        case MediaContainer::Error:
            fail("player error");
            break;
        default:
            break;
        }
    }

    EngineStatus status() const
    {
        EngineStatus result;
        result.state = state;
        result.positionUs = player ? toMicroseconds(player->position()) : 0;
        result.durationUs = durationUs;
        result.firstFrameReady = firstFrame;
        result.hasAudioTrack = hasAudioTrack;
        result.audioOutputOpen = player && player->hasAudio();
        result.clockQualityOk = clockQualityOk;
        if (player) {
            const VideoFrame lastFrame = player->lastFrame();
            result.presentedFrames = static_cast<std::uint64_t>(player->presentedFrames());
            result.droppedFrames = static_cast<std::uint64_t>(player->droppedFrames());
            if (player->presentedFrames() > 0) {
                result.lastFramePtsUs = toMicroseconds(lastFrame.pts);
                const double localSeconds = player->lastPresentedLocalSeconds();
                result.lastFramePresentUs =
                    localSeconds > 0.0 ? static_cast<protocol::MonoUs>(localSeconds * 1e6) : 0;
            }
        }
        return result;
    }

    QObject context;
    // 活动实例：门面自持 PlayerPlaybackCore（解码/音频/管线/帧队列/定时器/状态 store）；
    // 其渲染出口由 bindPlayer 建立。
    std::unique_ptr<MediaContainer> player;
    // 预热的下一条素材实例：已打开并解出首帧，切换时直接交换为活动实例。
    std::unique_ptr<MediaContainer> standby;
    // 切换后待回收的旧实例（延迟析构，等音频/解码线程退出）。
    std::unique_ptr<MediaContainer> retiring;
    QTimer* pollTimer = nullptr;
    QTimer* standbyTimer = nullptr;
    QTimer* retireTimer = nullptr;
    IPlayerEngineListener* listener = nullptr;
    std::function<void(const VideoFrame&)> frameCallback;
    std::function<void()> activePlayerChanged;

    EngineState state = EngineState::Idle;
    MediaSource source;
    protocol::PositionUs startPositionUs_ = 0;
    protocol::PositionUs durationUs = 0;
    protocol::MonoUs prepareStartUs = 0;
    int prepareRetries = 0;
    bool opening = false;
    bool firstFrame = false;
    bool clockQualityOk = false;
    bool hasAudioTrack = false;
    bool errorEmitted = false;
    // 预热时的定位校验：等待定位后的新帧真正渲染出来再宣告 Ready。
    bool seekIssued = false;
    bool seekVerified = false;
    qint64 seekFrameBase = 0;
    protocol::MonoUs seekIssuedUs = 0;
    // 预热实例（下一条素材）状态。
    std::string standbyPath;
    protocol::PositionUs standbyPositionUs = 0;
    protocol::MonoUs standbyStartUs = 0;
    bool standbyPrimed = false;
    // 输出参数：新建实例（含预热实例）时统一套用。
    bool gpuEnabled = false;
    // 轮播切换保留末帧：供清屏回调拦截空帧，并转发给当前活动内核。
    bool holdFrame = false;
    QSize outputBox;
    int volume = 100;
    bool muted = false;
};

SuperPlayerEngine::SuperPlayerEngine()
    : impl_(std::make_unique<Impl>())
{
    // 逐帧单步时由解码线程直接呈现目标帧，跨线程排队需要显式注册该类型，
    // 否则 Qt 会报 "Cannot queue arguments of type 'VideoFrame'" 并丢帧。
    qRegisterMetaType<VideoFrame>("VideoFrame");
}

SuperPlayerEngine::~SuperPlayerEngine() = default;

void SuperPlayerEngine::setListener(IPlayerEngineListener* listener)
{
    impl_->listener = listener;
}

bool SuperPlayerEngine::open(const std::string& materialPath,
                             protocol::PositionUs startPositionUs)
{
    Impl& d = *impl_;
    if (materialPath.empty()) {
        d.fail("empty material path");
        return false;
    }

    d.pollTimer->stop();
    d.opening = true;
    d.errorEmitted = false;
    d.firstFrame = false;
    d.clockQualityOk = false;
    d.hasAudioTrack = false;
    d.durationUs = 0;
    d.startPositionUs_ = startPositionUs;
    d.prepareRetries = 0;
    d.prepareStartUs = 0;
    d.seekIssued = false;
    d.seekVerified = false;
    d.seekFrameBase = 0;
    d.seekIssuedUs = 0;
    d.player->stop();

    // 命中预热实例：切换只做输出切换，不再打开/定位/解首帧。
    if (d.activateStandby(materialPath, startPositionUs)) {
        return true;
    }
    d.dropStandby();

    const MediaSource source =
        MediaSource::fromFile(QString::fromStdString(materialPath));
    d.source = source;
    if (source.type == MediaSourceType::Image) {
        d.opening = false;
        d.fail("image material is not supported");
        return false;
    }
    if (!d.player->open(source)) {
        d.opening = false;
        if (!d.errorEmitted) {
            d.fail("player open failed");
        }
        return false;
    }

    d.durationUs = toMicroseconds(d.player->duration());
    d.hasAudioTrack = d.player->hasAudioTrack();
    if (d.hasAudioTrack && !d.player->hasAudio()) {
        d.opening = false;
        d.fail("audio output unavailable");
        return false;
    }

    // 方案 B：进房阶段只加载文件（读时长/建解码器/开音频输出），不做真实起播，
    // 不解码、不上屏、不出声，也不启动预热轮询；界面保持黑屏。
    // 真正收到起播/Play 时由 playAt() 从目标位置开始解码播放。
    d.setState(EngineState::Preparing);
    d.opening = false;
    d.setState(EngineState::Ready);
    return true;
}

bool SuperPlayerEngine::play()
{
    Impl& d = *impl_;
    if (d.state == EngineState::Error || d.state == EngineState::Preparing) {
        return false;
    }
    d.player->play();
    return true;
}

bool SuperPlayerEngine::playAt(protocol::PositionUs positionUs)
{
    Impl& d = *impl_;
    if (d.state == EngineState::Error || d.state == EngineState::Preparing) {
        return false;
    }
    d.player->playAt(toSeconds(positionUs));
    return true;
}

bool SuperPlayerEngine::nudgeClock(std::int64_t deltaUs)
{
    Impl& d = *impl_;
    if (d.state != EngineState::Playing) {
        return false;
    }
    // deltaUs 可为负数，不能走无符号的 toSeconds（负数会被解释成天量正数，
    // 主时钟基准被一次性推走导致 4K 等高码率素材直接卡死）。
    d.player->nudgeClock(static_cast<double>(deltaUs) / 1'000'000.0);
    return true;
}

bool SuperPlayerEngine::pause()
{
    Impl& d = *impl_;
    if (d.state == EngineState::Error || d.state == EngineState::Preparing) {
        return false;
    }
    d.player->pause();
    return true;
}

bool SuperPlayerEngine::seek(protocol::PositionUs positionUs)
{
    Impl& d = *impl_;
    if (d.state == EngineState::Error || d.state == EngineState::Idle) {
        return false;
    }
    d.player->seek(toSeconds(positionUs));
    return true;
}

bool SuperPlayerEngine::seekExact(protocol::PositionUs positionUs)
{
    Impl& d = *impl_;
    if (d.state == EngineState::Error || d.state == EngineState::Idle) {
        return false;
    }
    // 精确寻址要解到目标帧；已经在目标一帧以内时直接视为就位，
    // 避免「先起播 → 暂停 → 回退定位」再白解一次首帧。
    if (std::fabs(d.player->position() - toSeconds(positionUs)) <= 0.04) {
        return true;
    }
    d.player->seekExact(toSeconds(positionUs));
    return true;
}

bool SuperPlayerEngine::stepFrameForward()
{
    Impl& d = *impl_;
    // 逐帧只在暂停态可用，避免播放中被时钟立即追平。
    if (d.state != EngineState::Paused || !d.player) {
        return false;
    }
    return d.player->stepFrameForward();
}

bool SuperPlayerEngine::stepFrameBackward()
{
    Impl& d = *impl_;
    if (d.state != EngineState::Paused || !d.player) {
        return false;
    }
    return d.player->stepFrameBackward();
}

bool SuperPlayerEngine::stop()
{
    Impl& d = *impl_;
    d.pollTimer->stop();
    d.firstFrame = false;
    d.clockQualityOk = false;
    d.player->stop();
    d.setState(EngineState::Stopped);
    return true;
}

bool SuperPlayerEngine::preload(const std::string& materialPath,
                                protocol::PositionUs startPositionUs)
{
    return impl_->preload(materialPath, startPositionUs);
}

bool SuperPlayerEngine::setMuted(bool muted)
{
    impl_->muted = muted;
    impl_->player->setMuted(muted);
    if (impl_->standby) {
        impl_->standby->setMuted(muted);
    }
    return true;
}

bool SuperPlayerEngine::setVolume(std::uint8_t volume)
{
    impl_->volume = volume;
    impl_->player->setVolume(static_cast<int>(volume));
    if (impl_->standby) {
        impl_->standby->setVolume(static_cast<int>(volume));
    }
    return true;
}

bool SuperPlayerEngine::setRate(double rate)
{
    if (!impl_->player) {
        return false;
    }
    impl_->player->setRate(rate);
    return true;
}

EngineStatus SuperPlayerEngine::status() const
{
    return impl_->status();
}

protocol::PositionUs SuperPlayerEngine::nextKeyframeUs(
    protocol::PositionUs positionUs) const
{
    const std::int64_t keyframe = impl_->player->nextKeyframeUs(positionUs);
    return keyframe < 0 ? 0 : static_cast<protocol::PositionUs>(keyframe);
}

void SuperPlayerEngine::setFrameCallback(std::function<void(const VideoFrame&)> callback)
{
    impl_->frameCallback = std::move(callback);
}

void SuperPlayerEngine::setGpuOutputEnabled(bool enabled)
{
    impl_->gpuEnabled = enabled;
    impl_->player->setGpuOutputEnabled(enabled);
    if (impl_->standby) {
        impl_->standby->setGpuOutputEnabled(enabled);
    }
}

void SuperPlayerEngine::setVideoOutputSize(const QSize& size)
{
    impl_->outputBox = size;
    impl_->player->setOutputBox(size);
    if (impl_->standby) {
        impl_->standby->setOutputBox(size);
    }
}

QImage SuperPlayerEngine::sourceFrameImage()
{
    return impl_->player->sourceFrameImage();
}

void SuperPlayerEngine::clearFrame()
{
    impl_->player->clearFrame();
}

void SuperPlayerEngine::holdLastFrame(bool on)
{
    Impl& d = *impl_;
    d.holdFrame = on;
    // 只作用于当前活动实例：预热实例尚未上屏，切换激活后由首帧直接覆盖。
    d.player->setHoldLastFrame(on);
    spInfo(QStringLiteral("Ui"),
           QStringLiteral("切换保留末帧 hold=%1").arg(on ? 1 : 0),
           QStringLiteral("播放器"));
}

MediaContainer* SuperPlayerEngine::mediaPlayer()
{
    return impl_->player.get();
}

void SuperPlayerEngine::setActivePlayerChangedCallback(std::function<void()> callback)
{
    impl_->activePlayerChanged = std::move(callback);
}

} // namespace syncplayer::player
