// [DEPRECATED] MediaPlayer 已停用（S6）：职责与接口由 MediaContainer 承接。
// 本文件保留不删，仅作弃用参考；已从 CMake 源列表移除，不再参与构建。
#include "mediaplayer.h"

#include "PlayerPlaybackCore.h"

// [LEGACY-S5] S5 之前的 MediaPlayer 实现已迁入 PlayerPlaybackCore.cpp；
// 原文完整保留在 mediaplayer.cpp.bak-s5（及后续 S2 各步备份）。
// 门面只保留 QObject 信号与同名方法逐条委托，不再重复保留旧实现体。

MediaPlayer::MediaPlayer(syncplayer::player::IWallClock& clock, QObject* parent)
    : QObject(parent)
    , m_core(std::make_unique<PlayerPlaybackCore>(clock))
{
    // 内核只经事件出口汇报；门面把出口转成对外的 QObject 信号。
    m_core->setSinks({
        [this](const VideoFrame& frame) { emit framePresented(frame); },
        [this]() { emit frameCleared(); },
        [this](PlaybackState state) { emit stateChanged(int(toLegacyState(state))); },
        [this](double position, double duration) { emit positionChanged(position, duration); },
        [this](const QString& message) { emit errorOccurred(message); },
        [this]() { emit finished(); },
        [this](double rate) { emit rateChanged(rate); },
        [this](int volume) { emit volumeChanged(volume); },
        [this](bool muted) { emit mutedChanged(muted); },
        [this](const QByteArray& data, int sampleRate, int channels, double pts,
               double duration) { emit audioData(data, sampleRate, channels, pts, duration); },
    });
}

MediaPlayer::~MediaPlayer()
{
    close();
}

void MediaPlayer::setPlayerId(const QString& id)
{
    m_playerId = id;
    m_core->setPlayerId(id);
}

bool MediaPlayer::open(const MediaSource& source)
{
    return m_core->open(source);
}

bool MediaPlayer::open(const MediaSource& source, bool withAudio)
{
    return m_core->open(source, withAudio);
}

bool MediaPlayer::openAudio()
{
    return m_core->openAudio();
}

void MediaPlayer::close()
{
    m_core->close();
}

void MediaPlayer::play()
{
    m_core->play();
}

void MediaPlayer::nudgeClock(double deltaSeconds)
{
    m_core->nudgeClock(deltaSeconds);
}

void MediaPlayer::playAt(double positionSeconds)
{
    m_core->playAt(positionSeconds);
}

void MediaPlayer::pause()
{
    m_core->pause();
}

void MediaPlayer::togglePause()
{
    m_core->togglePause();
}

void MediaPlayer::stop()
{
    m_core->stop();
}

void MediaPlayer::clearFrame()
{
    m_core->clearFrame();
}

void MediaPlayer::seek(double seconds)
{
    m_core->seek(seconds);
}

void MediaPlayer::seekExact(double seconds)
{
    m_core->seekExact(seconds);
}

MediaPlayer::State MediaPlayer::state() const
{
    return toLegacyState(m_core->state());
}

const syncplayer::player::PlayerStateData& MediaPlayer::stateData() const
{
    return m_core->stateData();
}

bool MediaPlayer::hasAudio() const
{
    return m_core->hasAudio();
}

bool MediaPlayer::hasAudioTrack() const
{
    return m_core->hasAudioTrack();
}

int MediaPlayer::audioSampleRate() const
{
    return m_core->audioSampleRate();
}

int MediaPlayer::audioChannels() const
{
    return m_core->audioChannels();
}

bool MediaPlayer::audioClockAvailable() const
{
    return m_core->audioClockAvailable();
}

bool MediaPlayer::hasVideo() const
{
    return m_core->hasVideo();
}

bool MediaPlayer::isImage() const
{
    return m_core->isImage();
}

double MediaPlayer::duration() const
{
    return m_core->duration();
}

double MediaPlayer::position() const
{
    return m_core->position();
}

std::int64_t MediaPlayer::nextKeyframeUs(std::int64_t positionUs) const
{
    return m_core->nextKeyframeUs(positionUs);
}

double MediaPlayer::frameRate() const
{
    return m_core->frameRate();
}

MediaSource MediaPlayer::mediaSource() const
{
    return m_core->mediaSource();
}

void MediaPlayer::setVolume(int percent)
{
    m_core->setVolume(percent);
}

int MediaPlayer::volume() const
{
    return m_core->volume();
}

void MediaPlayer::setMuted(bool muted)
{
    m_core->setMuted(muted);
}

bool MediaPlayer::isMuted() const
{
    return m_core->isMuted();
}

void MediaPlayer::setOutputBox(const QSize& size)
{
    m_core->setOutputBox(size);
}

void MediaPlayer::setGpuOutputEnabled(bool enabled)
{
    m_core->setGpuOutputEnabled(enabled);
}

QImage MediaPlayer::sourceFrameImage() const
{
    return FFmpegDecoder::sourceFrameToImage(m_core->lastFrame().sourceFrame);
}

void MediaPlayer::setRate(double rate)
{
    m_core->setRate(rate);
}

double MediaPlayer::rate() const
{
    return m_core->rate();
}

qint64 MediaPlayer::presentedFrames() const
{
    return m_core->presentedFrames();
}

qint64 MediaPlayer::droppedFrames() const
{
    return m_core->droppedFrames();
}

VideoFrame MediaPlayer::lastFrame() const
{
    return m_core->lastFrame();
}

double MediaPlayer::lastPresentedLocalSeconds() const
{
    return m_core->lastPresentedLocalSeconds();
}

MediaPlayer::State MediaPlayer::toLegacyState(PlaybackState state) noexcept
{
    switch (state) {
    case PlaybackState::Stopped:
        return Stopped;
    case PlaybackState::Playing:
        return Playing;
    case PlaybackState::Paused:
        return Paused;
    case PlaybackState::Error:
        return Error;
    }
    return Stopped;
}
