#include "audiooutput.h"

#include <QElapsedTimer>
#include <QMutex>
#include <QMutexLocker>
#include <QWaitCondition>

#include <alsa/asoundlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

#include "logger.h"

namespace {

constexpr int kPeriodFrames = 1024;
constexpr int kMaxWriteFrames = 1024;

QString alsaError(int code)
{
    return QString::fromUtf8(snd_strerror(code));
}

} // namespace

struct AudioOutput::Impl
{
    QMutex mutex;
    QWaitCondition wake;
    QByteArray ring;
    double basePts = 0.0;
    double lastPts = 0.0;
    bool hasClock = false;
    double framesRendered = 0.0;
    qint64 framesWritten = 0;
    quint64 generation = 0;
    int volume = 100;
    bool muted = false;
    int sampleRate = 48000;
    int channels = 2;

    std::atomic<bool> stop{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> flushRequest{false};
    std::atomic<qint64> deviceDelayFrames{0};

    snd_pcm_t* pcm = nullptr;
    QString error;
    std::thread thread;

    int frameBytes() const { return channels * 2; }

    bool openDevice(int preferredSampleRate, int preferredChannels)
    {
        sampleRate = qBound(8000, preferredSampleRate > 0 ? preferredSampleRate : 48000, 192000);
        channels = qBound(1, preferredChannels > 0 ? preferredChannels : 2, 2);

        const QByteArray requestedDevice = qgetenv("SP_ALSA_DEVICE");
        const QByteArray deviceName =
            requestedDevice.isEmpty() ? QByteArrayLiteral("default") : requestedDevice;

        int result = snd_pcm_open(&pcm, deviceName.constData(), SND_PCM_STREAM_PLAYBACK,
                                  SND_PCM_NONBLOCK);
        if (result < 0) {
            error = QStringLiteral("无法打开音频设备 %1: %2")
                        .arg(QString::fromUtf8(deviceName))
                        .arg(alsaError(result));
            pcm = nullptr;
            return false;
        }

        snd_pcm_hw_params_t* params = nullptr;
        snd_pcm_hw_params_alloca(&params);
        if ((result = snd_pcm_hw_params_any(pcm, params)) < 0 ||
            (result = snd_pcm_hw_params_set_access(pcm, params,
                                                   SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
            (result = snd_pcm_hw_params_set_format(pcm, params,
                                                   SND_PCM_FORMAT_S16_LE)) < 0) {
            error = QStringLiteral("音频参数初始化失败: %1").arg(alsaError(result));
            closeDevice();
            return false;
        }

        unsigned int rate = static_cast<unsigned int>(sampleRate);
        int direction = 0;
        if ((result = snd_pcm_hw_params_set_rate_near(pcm, params, &rate, &direction)) < 0) {
            error = QStringLiteral("设置采样率失败: %1").arg(alsaError(result));
            closeDevice();
            return false;
        }
        unsigned int channelCount = static_cast<unsigned int>(channels);
        if ((result = snd_pcm_hw_params_set_channels_near(pcm, params, &channelCount)) < 0) {
            error = QStringLiteral("设置声道数失败: %1").arg(alsaError(result));
            closeDevice();
            return false;
        }

        snd_pcm_uframes_t period = kPeriodFrames;
        if ((result = snd_pcm_hw_params_set_period_size_near(
                 pcm, params, &period, &direction)) < 0) {
            error = QStringLiteral("设置音频周期失败: %1").arg(alsaError(result));
            closeDevice();
            return false;
        }
        snd_pcm_uframes_t buffer = period * 4;
        if ((result = snd_pcm_hw_params_set_buffer_size_near(pcm, params, &buffer)) < 0) {
            error = QStringLiteral("设置音频缓冲失败: %1").arg(alsaError(result));
            closeDevice();
            return false;
        }

        if ((result = snd_pcm_hw_params(pcm, params)) < 0 ||
            (result = snd_pcm_prepare(pcm)) < 0) {
            error = QStringLiteral("应用音频参数失败: %1").arg(alsaError(result));
            closeDevice();
            return false;
        }

        sampleRate = static_cast<int>(rate);
        channels = static_cast<int>(channelCount);
        return true;
    }

    void closeDevice()
    {
        if (pcm != nullptr) {
            snd_pcm_drop(pcm);
            snd_pcm_close(pcm);
            pcm = nullptr;
        }
    }

    void renderLoop()
    {
        std::vector<std::uint8_t> buffer;
        bool lastPaused = false;

        while (!stop.load()) {
            if (flushRequest.exchange(false)) {
                snd_pcm_drop(pcm);
                snd_pcm_prepare(pcm);
                QMutexLocker locker(&mutex);
                framesWritten = 0;
                framesRendered = 0.0;
                deviceDelayFrames.store(0);
                lastPaused = paused.load();
                if (lastPaused) {
                    snd_pcm_pause(pcm, 1);
                }
            }

            const bool nowPaused = paused.load();
            if (nowPaused != lastPaused) {
                lastPaused = nowPaused;
                if (snd_pcm_pause(pcm, nowPaused ? 1 : 0) < 0) {
                    // 某些插件不支持 pause；退化为停止写入，缓冲耗尽后自然静音。
                    if (!nowPaused) {
                        snd_pcm_prepare(pcm);
                    }
                }
            }

            if (nowPaused) {
                QMutexLocker locker(&mutex);
                wake.wait(&mutex, 20);
                continue;
            }

            int bytesPerFrame = frameBytes();
            int frames = 0;
            quint64 bufferGeneration = 0;
            {
                QMutexLocker locker(&mutex);
                if (ring.isEmpty()) {
                    wake.wait(&mutex, 20);
                    continue;
                }
                frames = std::min<int>(kMaxWriteFrames, ring.size() / bytesPerFrame);
                if (frames <= 0) {
                    wake.wait(&mutex, 20);
                    continue;
                }
                bufferGeneration = generation;
                buffer.resize(static_cast<std::size_t>(frames * bytesPerFrame));
                std::memcpy(buffer.data(), ring.constData(),
                            static_cast<std::size_t>(frames * bytesPerFrame));
            }

            snd_pcm_wait(pcm, 50);
            const snd_pcm_sframes_t written = snd_pcm_writei(pcm, buffer.data(), frames);
            if (written < 0) {
                if (written == -EAGAIN) {
                    snd_pcm_wait(pcm, 10);
                    continue;
                }
                if (written == -EPIPE) {
                    snd_pcm_prepare(pcm);
                    continue;
                }
                if (written == -ESTRPIPE) {
                    while (snd_pcm_resume(pcm) == -EAGAIN && !stop.load()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    snd_pcm_prepare(pcm);
                    continue;
                }
                spWarn(QStringLiteral("Audio"),
                       QStringLiteral("ALSA 写入失败: %1").arg(alsaError(int(written))),
                       QString());
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }

            if (written == 0) {
                continue;
            }

            {
                QMutexLocker locker(&mutex);
                if (bufferGeneration != generation) {
                    // clear() 已发生，丢弃本次写入对应的旧数据，不触碰新 ring。
                    continue;
                }
                const int consumed = int(written) * bytesPerFrame;
                ring.remove(0, std::min(consumed, ring.size()));
                framesWritten += written;

                snd_pcm_sframes_t delay = 0;
                if (snd_pcm_delay(pcm, &delay) == 0 && delay >= 0) {
                    framesRendered = double(framesWritten - delay);
                    deviceDelayFrames.store(delay);
                } else {
                    framesRendered = double(framesWritten);
                    deviceDelayFrames.store(0);
                }
                if (framesRendered < 0.0) {
                    framesRendered = 0.0;
                }
            }
        }

        closeDevice();
    }
};

AudioOutput::AudioOutput() = default;

AudioOutput::~AudioOutput()
{
    close();
}

bool AudioOutput::open(int preferredSampleRate, int channels)
{
    close();

    auto* impl = new Impl;
    impl->volume = m_volume;
    impl->muted = m_muted;

    if (!impl->openDevice(preferredSampleRate, channels)) {
        m_lastError = impl->error;
        delete impl;
        spWarn(QStringLiteral("Audio"),
               QStringLiteral("音频设备打开失败，按无音频方式播放: %1").arg(m_lastError),
               m_playerId);
        return false;
    }

    try {
        impl->thread = std::thread([impl] { impl->renderLoop(); });
    } catch (const std::exception& exception) {
        impl->closeDevice();
        m_lastError = QStringLiteral("音频渲染线程创建失败: %1")
                          .arg(QString::fromUtf8(exception.what()));
        delete impl;
        return false;
    }

    m_d = impl;
    m_sampleRate = impl->sampleRate;
    m_channels = impl->channels;
    m_paused = false;
    m_lastError.clear();

    spInfo(QStringLiteral("Audio"),
           QStringLiteral("ALSA 音频输出已打开: %1Hz / %2ch / S16")
               .arg(m_sampleRate)
               .arg(m_channels),
           m_playerId);
    return true;
}

void AudioOutput::close()
{
    Impl* impl = m_d;
    m_d = nullptr;
    m_sampleRate = 0;
    m_channels = 0;
    m_paused = false;
    if (impl == nullptr) {
        return;
    }

    impl->stop.store(true);
    impl->paused.store(false);
    {
        QMutexLocker locker(&impl->mutex);
        impl->wake.wakeAll();
    }
    if (impl->thread.joinable()) {
        impl->thread.join();
    }
    delete impl;
}

bool AudioOutput::isOpen() const
{
    return m_d != nullptr;
}

void AudioOutput::clear()
{
    if (m_d == nullptr) {
        return;
    }
    QMutexLocker locker(&m_d->mutex);
    m_d->ring.clear();
    ++m_d->generation;
    m_d->framesWritten = 0;
    m_d->framesRendered = 0.0;
    m_d->hasClock = false;
    m_d->basePts = 0.0;
    m_d->lastPts = 0.0;
    m_d->deviceDelayFrames.store(0);
    m_d->flushRequest.store(true);
    m_d->wake.wakeAll();
}

void AudioOutput::setPaused(bool paused)
{
    m_paused = paused;
    if (m_d != nullptr) {
        m_d->paused.store(paused);
        QMutexLocker locker(&m_d->mutex);
        m_d->wake.wakeAll();
    }
}

void AudioOutput::setVolume(int percent)
{
    m_volume = qBound(0, percent, 100);
    if (m_d != nullptr) {
        QMutexLocker locker(&m_d->mutex);
        m_d->volume = m_volume;
    }
}

void AudioOutput::setMuted(bool muted)
{
    m_muted = muted;
    if (m_d != nullptr) {
        QMutexLocker locker(&m_d->mutex);
        m_d->muted = muted;
    }
}

bool AudioOutput::feed(const uint8_t* data, int bytes, double pts, double)
{
    if (data == nullptr || bytes <= 0 || m_d == nullptr) {
        return false;
    }

    Impl* impl = m_d;
    const int bytesPerFrame = impl->frameBytes();
    const int payload = bytes - bytes % bytesPerFrame;
    if (payload <= 0) {
        return false;
    }

    QMutexLocker locker(&impl->mutex);
    if (!impl->hasClock) {
        impl->basePts = pts;
        impl->framesRendered = 0.0;
    }

    const double gain = impl->muted ? 0.0 : double(impl->volume) / 100.0;
    if (gain >= 0.999) {
        impl->ring.append(reinterpret_cast<const char*>(data), payload);
    } else {
        const int samples = payload / 2;
        m_scratch.resize(payload);
        const short* source = reinterpret_cast<const short*>(data);
        short* target = reinterpret_cast<short*>(m_scratch.data());
        for (int i = 0; i < samples; ++i) {
            const int value = int(std::lround(double(source[i]) * gain));
            target[i] = short(std::max(-32768, std::min(32767, value)));
        }
        impl->ring.append(m_scratch.constData(), payload);
    }

    const int cap = impl->sampleRate * bytesPerFrame;
    if (impl->ring.size() > cap) {
        impl->ring.remove(0, impl->ring.size() - cap);
    }

    impl->hasClock = true;
    impl->lastPts = pts;
    impl->wake.wakeAll();
    return true;
}

int AudioOutput::queuedBytes() const
{
    if (m_d == nullptr) {
        return 0;
    }
    QMutexLocker locker(&m_d->mutex);
    const qint64 deviceBytes = m_d->deviceDelayFrames.load() * m_d->frameBytes();
    const qint64 total = m_d->ring.size() + deviceBytes;
    return int(std::min<qint64>(total, std::numeric_limits<int>::max()));
}

double AudioOutput::playbackClock() const
{
    if (m_d == nullptr) {
        return 0.0;
    }
    QMutexLocker locker(&m_d->mutex);
    if (!m_d->hasClock || m_d->sampleRate <= 0) {
        return m_d->lastPts;
    }
    return m_d->basePts + m_d->framesRendered / double(m_d->sampleRate);
}

bool AudioOutput::hasClock() const
{
    if (m_d == nullptr) {
        return false;
    }
    QMutexLocker locker(&m_d->mutex);
    return m_d->hasClock;
}
