#include "mediacontainer.h"

#include "PlayerPlaybackCore.h"

// [S6-MEDIA-CONTAINER] 本文件由 mediaplayer.cpp 整文件复制承接而来：
// 职责与对外接口与 MediaPlayer 一致，内部继续逐条委托 PlayerPlaybackCore。
// 旧 MediaPlayer 保留不删，但已标记弃用，不再被使用处调用。

MediaContainer::MediaContainer(syncplayer::player::IWallClock& clock, QObject* parent)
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

MediaContainer::~MediaContainer()
{
    close();
}

void MediaContainer::setPlayerId(const QString& id)
{
    m_playerId = id;
    m_core->setPlayerId(id);
}

bool MediaContainer::open(const MediaSource& source)
{
    return m_core->open(source);
}

bool MediaContainer::open(const MediaSource& source, bool withAudio)
{
    return m_core->open(source, withAudio);
}

bool MediaContainer::openAudio()
{
    return m_core->openAudio();
}

void MediaContainer::close()
{
    m_core->close();
}

void MediaContainer::play()
{
    m_core->play();
}

void MediaContainer::nudgeClock(double deltaSeconds)
{
    m_core->nudgeClock(deltaSeconds);
}

void MediaContainer::playAt(double positionSeconds)
{
    m_core->playAt(positionSeconds);
}

void MediaContainer::pause()
{
    m_core->pause();
}

void MediaContainer::togglePause()
{
    m_core->togglePause();
}

void MediaContainer::stop()
{
    m_core->stop();
}

void MediaContainer::clearFrame()
{
    m_core->clearFrame();
}

void MediaContainer::setHoldLastFrame(bool hold)
{
    m_core->setHoldLastFrame(hold);
}

void MediaContainer::seek(double seconds)
{
    m_core->seek(seconds);
}

void MediaContainer::seekExact(double seconds)
{
    m_core->seekExact(seconds);
}

void MediaContainer::seekToFrame(qint64 frameIndex)
{
    m_core->seekToFrame(frameIndex);
}

bool MediaContainer::stepFrameForward()
{
    return m_core->stepFrameForward();
}

bool MediaContainer::stepFrameBackward()
{
    return m_core->stepFrameBackward();
}

qint64 MediaContainer::currentFrameIndex() const
{
    return m_core->currentFrameIndex();
}

qint64 MediaContainer::frameCount() const
{
    return m_core->frameCount();
}

MediaContainer::State MediaContainer::state() const
{
    return toLegacyState(m_core->state());
}

const syncplayer::player::PlayerStateData& MediaContainer::stateData() const
{
    return m_core->stateData();
}

bool MediaContainer::hasAudio() const
{
    return m_core->hasAudio();
}

bool MediaContainer::hasAudioTrack() const
{
    return m_core->hasAudioTrack();
}

int MediaContainer::audioSampleRate() const
{
    return m_core->audioSampleRate();
}

int MediaContainer::audioChannels() const
{
    return m_core->audioChannels();
}

bool MediaContainer::audioClockAvailable() const
{
    return m_core->audioClockAvailable();
}

bool MediaContainer::hasVideo() const
{
    return m_core->hasVideo();
}

bool MediaContainer::isImage() const
{
    return m_core->isImage();
}

double MediaContainer::duration() const
{
    return m_core->duration();
}

double MediaContainer::position() const
{
    return m_core->position();
}

std::int64_t MediaContainer::nextKeyframeUs(std::int64_t positionUs) const
{
    return m_core->nextKeyframeUs(positionUs);
}

double MediaContainer::frameRate() const
{
    return m_core->frameRate();
}

MediaSource MediaContainer::mediaSource() const
{
    return m_core->mediaSource();
}

void MediaContainer::setVolume(int percent)
{
    m_core->setVolume(percent);
}

int MediaContainer::volume() const
{
    return m_core->volume();
}

void MediaContainer::setMuted(bool muted)
{
    m_core->setMuted(muted);
}

bool MediaContainer::isMuted() const
{
    return m_core->isMuted();
}

void MediaContainer::setOutputBox(const QSize& size)
{
    m_core->setOutputBox(size);
}

void MediaContainer::setPresentedSignature(const QString& signature, double ptsSeconds)
{
    m_core->setPresentedSignature(signature, ptsSeconds);
}

void MediaContainer::setGpuOutputEnabled(bool enabled)
{
    m_core->setGpuOutputEnabled(enabled);
}

QImage MediaContainer::sourceFrameImage() const
{
    return FFmpegDecoder::sourceFrameToImage(m_core->lastFrame().sourceFrame);
}

void MediaContainer::setRate(double rate)
{
    m_core->setRate(rate);
}

double MediaContainer::rate() const
{
    return m_core->rate();
}

qint64 MediaContainer::presentedFrames() const
{
    return m_core->presentedFrames();
}

qint64 MediaContainer::droppedFrames() const
{
    return m_core->droppedFrames();
}

VideoFrame MediaContainer::lastFrame() const
{
    return m_core->lastFrame();
}

double MediaContainer::lastPresentedLocalSeconds() const
{
    return m_core->lastPresentedLocalSeconds();
}

MediaContainer::State MediaContainer::toLegacyState(PlaybackState state) noexcept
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
