#include "audiooutput.h"

#include <QMutex>
#include <QMutexLocker>
#include <QWaitCondition>
#include <QElapsedTimer>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32_WINNT
#undef _WIN32_WINNT
#endif
#define _WIN32_WINNT 0x0600  // GetTickCount64 / WASAPI 需要 Vista+
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#include "logger.h"

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

namespace {

// WASAPI 接口的 GUID：MinGW 的 libuuid 不导出这些符号，这里直接按值定义，避免额外链接依赖
const CLSID kClsidMMDeviceEnumerator =
    {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID kIIDIMMDeviceEnumerator =
    {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const IID kIIDIAudioClient =
    {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
const IID kIIDIAudioRenderClient =
    {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};

QString hrText(HRESULT hr)
{
    wchar_t* buffer = nullptr;
    const DWORD chars = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
                                           | FORMAT_MESSAGE_IGNORE_INSERTS,
                                       nullptr, DWORD(hr), 0, reinterpret_cast<wchar_t*>(&buffer),
                                       0, nullptr);
    QString text = chars > 0 ? QString::fromWCharArray(buffer, int(chars)).trimmed()
                             : QStringLiteral("0x%1").arg(quint32(hr), 8, 16, QLatin1Char('0'));
    if (buffer)
        LocalFree(buffer);
    return text;
}

} // namespace

// 渲染线程持有的全部状态：GUI 线程只操作 ring/volume 等加锁字段与 stop 标志
struct AudioOutput::Impl
{
    QMutex mutex;              // 保护 ring / 时钟 / 音量
    QByteArray ring;
    double basePts = 0.0;
    double lastPts = 0.0;
    bool hasClock = false;
    qint64 framesRendered = 0;
    int volume = 100;
    bool muted = false;
    int sampleRate = 48000;
    int channels = 2;

    QMutex readyMutex;
    QWaitCondition readyCond;
    bool ready = false;
    bool opened = false;
    QString error;

    std::atomic<bool> stop{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> flushRequest{false};

    HANDLE thread = nullptr;
    // 引用计数：创建方一份 + 渲染线程一份。任一方先释放都不影响另一方访问，
    // 最后释放的一方负责 delete，避免“等待超时后上下文无人回收”。
    std::atomic<int> refs{1};

    // #region debug-point audio-stage
    // 渲染线程当前阶段：close() 超时时据此判断卡在哪个 WASAPI/COM 调用
    enum Stage : int {
        StageIdle = 0,
        StageCoInit,
        StageCreateEnumerator,
        StageGetEndpoint,
        StageActivate,
        StageInitialize,
        StageGetBufferSize,
        StageGetService,
        StageCreateEvent,
        StageSetEvent,
        StageStart,
        StageWaitEvent,
        StageStop,
        StageReset,
        StagePadding,
        StageGetBuffer,
        StageReleaseBuffer,
        StageReleaseAll,
        StageCoUninit,
    };

    std::atomic<int> stage{StageIdle};
    std::atomic<qint64> stageEnterTick{0};
    std::atomic<qint64> stopRequestedTick{0};

    static const char* stageName(int value)
    {
        switch (value) {
        case StageCoInit: return "CoInitializeEx";
        case StageCreateEnumerator: return "CoCreateInstance(MMDeviceEnumerator)";
        case StageGetEndpoint: return "GetDefaultAudioEndpoint";
        case StageActivate: return "IMMDevice::Activate";
        case StageInitialize: return "IAudioClient::Initialize";
        case StageGetBufferSize: return "GetBufferSize";
        case StageGetService: return "GetService(IAudioRenderClient)";
        case StageCreateEvent: return "CreateEventW";
        case StageSetEvent: return "SetEventHandle";
        case StageStart: return "IAudioClient::Start";
        case StageWaitEvent: return "WaitForSingleObject(audioEvent)";
        case StageStop: return "IAudioClient::Stop";
        case StageReset: return "IAudioClient::Reset";
        case StagePadding: return "GetCurrentPadding";
        case StageGetBuffer: return "IAudioRenderClient::GetBuffer";
        case StageReleaseBuffer: return "IAudioRenderClient::ReleaseBuffer";
        case StageReleaseAll: return "Release(WASAPI/COM)";
        case StageCoUninit: return "CoUninitialize";
        default: return "idle";
        }
    }

    void markStage(int value)
    {
        stage.store(value);
        stageEnterTick.store(qint64(GetTickCount64()));
    }
    // #endregion

    // 释放一份引用；最后一份由调用者负责销毁
    static void release(Impl* impl)
    {
        if (impl && impl->refs.fetch_sub(1) == 1)
            delete impl;
    }

    static DWORD WINAPI entry(LPVOID param)
    {
        auto* self = static_cast<Impl*>(param);
        self->run();
        // #region debug-point audio-exit
        // 用于区分“真卡死”和“只是超过 300ms 才退完”
        const qint64 stopTick = self->stopRequestedTick.load();
        if (stopTick > 0) {
            const qint64 totalMs = qint64(GetTickCount64()) - stopTick;
            if (totalMs >= 300) {
                spWarn(QStringLiteral("Audio"),
                       QStringLiteral("渲染线程最终在 %1 ms 后退出（最后阶段 %2）")
                           .arg(totalMs)
                           .arg(QString::fromLatin1(stageName(self->stage.load()))));
            }
        }
        // #endregion
        release(self);
        return 0;
    }

    bool startThread()
    {
        thread = CreateThread(nullptr, 0, &Impl::entry, this, 0, nullptr);
        if (!thread)
            return false;
        refs.fetch_add(1);   // 渲染线程持有第二份引用
        return true;
    }

    void publishReady(bool ok, const QString& message)
    {
        QMutexLocker locker(&readyMutex);
        ready = true;
        opened = ok;
        error = message;
        readyCond.wakeAll();
    }

    int frameBytes() const { return channels * 2; }

    void run();
};

void AudioOutput::Impl::run()
{
    // #region debug-point audio-stage
    markStage(StageCoInit);
    // #endregion
    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    HANDLE audioEvent = nullptr;
    WAVEFORMATEX format{};
    UINT32 bufferFrames = 0;
    bool started = false;
    QString error;

    // 期望格式：16bit 交错 PCM；采样率/声道数由解码端重采样对齐
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = WORD(channels);
    format.nSamplesPerSec = DWORD(sampleRate);
    format.wBitsPerSample = 16;
    format.nBlockAlign = WORD(format.nChannels * format.wBitsPerSample / 8);
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
    format.cbSize = 0;

    const DWORD shareFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK
                             | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
                             | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

    do {
        // #region debug-point audio-stage
        markStage(StageCreateEnumerator);
        // #endregion
        HRESULT hr = CoCreateInstance(kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                      kIIDIMMDeviceEnumerator,
                                      reinterpret_cast<void**>(&enumerator));
        if (FAILED(hr)) {
            error = QStringLiteral("音频设备枚举失败: %1").arg(hrText(hr));
            break;
        }
        // #region debug-point audio-stage
        markStage(StageGetEndpoint);
        // #endregion
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr) || !device) {
            error = QStringLiteral("没有可用的音频输出设备: %1").arg(hrText(hr));
            break;
        }
        // #region debug-point audio-stage
        markStage(StageActivate);
        // #endregion
        hr = device->Activate(kIIDIAudioClient, CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(&client));
        if (FAILED(hr) || !client) {
            error = QStringLiteral("音频客户端创建失败: %1").arg(hrText(hr));
            break;
        }

        // #region debug-point audio-stage
        markStage(StageInitialize);
        // #endregion
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, shareFlags, 500000, 0, &format, nullptr);
        if (FAILED(hr)) {
            // 少数驱动不支持自动转换：退化为设备混音采样率，仍保持 S16 双声道
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(client->GetMixFormat(&mix)) && mix) {
                sampleRate = int(mix->nSamplesPerSec);
                format.nSamplesPerSec = mix->nSamplesPerSec;
                format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
                CoTaskMemFree(mix);
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, shareFlags, 500000, 0, &format,
                                        nullptr);
            }
        }
        if (FAILED(hr)) {
            error = QStringLiteral("音频设备初始化失败: %1").arg(hrText(hr));
            break;
        }

        // #region debug-point audio-stage
        markStage(StageGetBufferSize);
        // #endregion
        hr = client->GetBufferSize(&bufferFrames);
        if (FAILED(hr) || bufferFrames == 0) {
            error = QStringLiteral("音频缓冲区获取失败: %1").arg(hrText(hr));
            break;
        }
        // #region debug-point audio-stage
        markStage(StageGetService);
        // #endregion
        hr = client->GetService(kIIDIAudioRenderClient, reinterpret_cast<void**>(&render));
        if (FAILED(hr) || !render) {
            error = QStringLiteral("音频渲染接口获取失败: %1").arg(hrText(hr));
            break;
        }
        // #region debug-point audio-stage
        markStage(StageCreateEvent);
        // #endregion
        audioEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!audioEvent) {
            error = QStringLiteral("音频事件创建失败");
            break;
        }
        // #region debug-point audio-stage
        markStage(StageSetEvent);
        // #endregion
        hr = client->SetEventHandle(audioEvent);
        if (FAILED(hr)) {
            error = QStringLiteral("音频事件绑定失败: %1").arg(hrText(hr));
            break;
        }
    } while (false);

    auto releaseAll = [&]() {
        // #region debug-point audio-stage
        markStage(StageReleaseAll);
        // #endregion
        if (started && client) {
            // #region debug-point audio-stage
            markStage(StageStop);
            // #endregion
            client->Stop();
        }
        started = false;
        if (render)
            render->Release();
        if (client)
            client->Release();
        if (device)
            device->Release();
        if (enumerator)
            enumerator->Release();
        if (audioEvent)
            CloseHandle(audioEvent);
        if (SUCCEEDED(comResult)) {
            // #region debug-point audio-stage
            markStage(StageCoUninit);
            // #endregion
            CoUninitialize();
        }
    };

    if (!error.isEmpty()) {
        publishReady(false, error);
        releaseAll();
        return;
    }

    publishReady(true, QString());

    // 预填静音后启动，之后每次事件只补足当前可写空间
    BYTE* initial = nullptr;
    // #region debug-point audio-stage
    markStage(StageGetBuffer);
    // #endregion
    if (SUCCEEDED(render->GetBuffer(bufferFrames, &initial)))
        render->ReleaseBuffer(bufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
    // #region debug-point audio-stage
    markStage(StageStart);
    // #endregion
    started = SUCCEEDED(client->Start());
    // 连续失败计数：设备被抢占/失效时 WASAPI 会持续失败，不能静默空转，
    // 否则解码线程会卡在音频背压上、预热永远拿不到时钟。
    constexpr int kMaxRenderFailures = 100;   // 20ms × 100 ≈ 2s
    int renderFailures = 0;

    while (!stop.load()) {
        if (paused.load()) {
            if (started) {
                // #region debug-point audio-stage
                markStage(StageStop);
                // #endregion
                client->Stop();
                started = false;
            }
            // #region debug-point audio-stage
            markStage(StageWaitEvent);
            // #endregion
            WaitForSingleObject(audioEvent, 20);
            continue;
        }

        if (flushRequest.exchange(false)) {
            if (started) {
                // #region debug-point audio-stage
                markStage(StageStop);
                // #endregion
                client->Stop();
                started = false;
            }
            // #region debug-point audio-stage
            markStage(StageReset);
            // #endregion
            client->Reset();
            QMutexLocker locker(&mutex);
            ring.clear();
            framesRendered = 0;
            hasClock = false;
            continue;
        }

        if (!started) {
            BYTE* silence = nullptr;
            // #region debug-point audio-stage
            markStage(StageGetBuffer);
            // #endregion
            if (SUCCEEDED(render->GetBuffer(bufferFrames, &silence)))
                render->ReleaseBuffer(bufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
            // #region debug-point audio-stage
            markStage(StageStart);
            // #endregion
            started = SUCCEEDED(client->Start());
            if (!started) {
                if (++renderFailures >= kMaxRenderFailures) {
                    spWarn(QStringLiteral("Audio"),
                           QStringLiteral("音频设备连续启动失败 %1 次，关闭音频输出等待重开")
                               .arg(renderFailures));
                    QMutexLocker locker(&mutex);
                    hasClock = false;
                    releaseAll();
                    return;
                }
                // #region debug-point audio-stage
                markStage(StageWaitEvent);
                // #endregion
                WaitForSingleObject(audioEvent, 20);
                continue;
            }
            renderFailures = 0;
        }

        // #region debug-point audio-stage
        markStage(StageWaitEvent);
        // #endregion
        WaitForSingleObject(audioEvent, 20);
        if (stop.load() || paused.load() || flushRequest.load())
            continue;

        UINT32 padding = 0;
        // #region debug-point audio-stage
        markStage(StagePadding);
        // #endregion
        const HRESULT paddingHr = client->GetCurrentPadding(&padding);
        if (FAILED(paddingHr)) {
            if (++renderFailures >= kMaxRenderFailures) {
                spWarn(QStringLiteral("Audio"),
                       QStringLiteral("音频设备持续取缓冲状态失败（%1），关闭音频输出等待重开")
                           .arg(hrText(paddingHr)));
                QMutexLocker locker(&mutex);
                hasClock = false;
                releaseAll();
                return;
            }
            continue;
        }
        renderFailures = 0;
        const UINT32 available = bufferFrames > padding ? bufferFrames - padding : 0;
        if (available == 0)
            continue;

        BYTE* output = nullptr;
        // #region debug-point audio-stage
        markStage(StageGetBuffer);
        // #endregion
        const HRESULT bufferHr = render->GetBuffer(available, &output);
        if (FAILED(bufferHr) || !output) {
            if (++renderFailures >= kMaxRenderFailures) {
                spWarn(QStringLiteral("Audio"),
                       QStringLiteral("音频设备持续取缓冲失败（%1），关闭音频输出等待重开")
                           .arg(hrText(bufferHr)));
                QMutexLocker locker(&mutex);
                hasClock = false;
                releaseAll();
                return;
            }
            continue;
        }
        renderFailures = 0;

        const int bytesPerFrame = frameBytes();
        qint64 taken = 0;
        {
            QMutexLocker locker(&mutex);
            const qint64 framesInRing = ring.size() / bytesPerFrame;
            taken = std::min<qint64>(framesInRing, qint64(available));
            if (taken > 0) {
                memcpy(output, ring.constData(), size_t(taken) * size_t(bytesPerFrame));
                ring.remove(0, int(taken * bytesPerFrame));
                framesRendered += taken;
            }
        }
        if (taken < qint64(available)) {
            // 欠载部分补静音，避免把设备缓冲里的旧数据重复送出去
            memset(output + taken * bytesPerFrame, 0,
                   size_t(available - taken) * size_t(bytesPerFrame));
        }
        // #region debug-point audio-stage
        markStage(StageReleaseBuffer);
        // #endregion
        render->ReleaseBuffer(available, 0);
    }

    releaseAll();
}

AudioOutput::AudioOutput() = default;

AudioOutput::~AudioOutput()
{
    close();
}

bool AudioOutput::open(int preferredSampleRate, int channels)
{
    close();

    auto* impl = new Impl;
    impl->sampleRate = qBound(8000, preferredSampleRate > 0 ? preferredSampleRate : 48000, 192000);
    impl->channels = qBound(1, channels > 0 ? channels : 2, 2);
    impl->volume = m_volume;
    impl->muted = m_muted;

    if (!impl->startThread()) {
        m_lastError = QStringLiteral("音频渲染线程创建失败");
        delete impl;
        spWarn(QStringLiteral("Audio"),
               QStringLiteral("音频设备打开失败，按无音频方式播放: %1").arg(m_lastError),
               m_playerId);
        return false;
    }

    // COM/WASAPI 全部在渲染线程内完成，这里只等初始化结果，避免 GUI 线程直接碰设备
    bool ok = false;
    QString error;
    {
        QMutexLocker locker(&impl->readyMutex);
        if (!impl->ready)
            impl->readyCond.wait(&impl->readyMutex, 3000);
        ok = impl->ready && impl->opened;
        error = impl->error;
    }

    if (!ok) {
        m_lastError = error.isEmpty() ? QStringLiteral("音频设备初始化超时") : error;
        impl->stop.store(true);
        // #region debug-point audio-stage
        impl->stopRequestedTick.store(qint64(GetTickCount64()));
        // #endregion
        const bool exited = WaitForSingleObject(impl->thread, 300) == WAIT_OBJECT_0;
        // #region debug-point audio-stage
        const int stuckStage = impl->stage.load();
        const qint64 stageTick = impl->stageEnterTick.load();
        const qint64 dwellMs = stageTick > 0 ? qint64(GetTickCount64()) - stageTick : 0;
        // #endregion
        CloseHandle(impl->thread);
        // 线程已退出则此处立即销毁；未退出则只释放自己的引用，由线程结束时销毁
        Impl::release(impl);
        if (!exited) {
            spWarn(QStringLiteral("Audio"),
                   QStringLiteral("渲染线程未在 300ms 内退出（停在 %1，已停留 %2 ms），改由线程结束时回收")
                       .arg(QString::fromLatin1(Impl::stageName(stuckStage)))
                       .arg(dwellMs),
                   m_playerId);
        }
        spWarn(QStringLiteral("Audio"),
               QStringLiteral("音频设备打开失败，按无音频方式播放: %1").arg(m_lastError),
               m_playerId);
        return false;
    }

    m_d = impl;
    m_sampleRate = impl->sampleRate;
    m_channels = impl->channels;
    m_paused = false;
    m_lastError.clear();

    spInfo(QStringLiteral("Audio"),
           QStringLiteral("音频输出已打开: %1Hz / %2ch / S16")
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
    if (!impl)
        return;

    impl->stop.store(true);
    // #region debug-point audio-stage
    impl->stopRequestedTick.store(qint64(GetTickCount64()));
    // #endregion
    // 限时等待：设备异常时只释放自己的引用，上下文由渲染线程退出时销毁，
    // 既不会把关闭流程拖死，也不会随每次切歌/退出累积泄漏
    QElapsedTimer timer;
    timer.start();
    const bool exited = WaitForSingleObject(impl->thread, 300) == WAIT_OBJECT_0;
    // #region debug-point audio-stage
    // 必须在 release 之前读取：release 可能立即 delete impl
    const int stuckStage = impl->stage.load();
    const qint64 stageTick = impl->stageEnterTick.load();
    const qint64 dwellMs = stageTick > 0 ? qint64(GetTickCount64()) - stageTick : 0;
    // #endregion
    CloseHandle(impl->thread);
    Impl::release(impl);
    if (!exited) {
        spWarn(QStringLiteral("Audio"),
               QStringLiteral("音频渲染线程未在 300ms 内退出（停在 %1，已停留 %2 ms），改由线程结束时回收")
                   .arg(QString::fromLatin1(Impl::stageName(stuckStage)))
                   .arg(dwellMs),
               m_playerId);
        return;
    }
    const qint64 ms = timer.elapsed();
    if (ms >= 50)
        spInfo(QStringLiteral("Audio"),
               QStringLiteral("音频设备关闭耗时 %1 ms").arg(ms), m_playerId);
}

bool AudioOutput::isOpen() const
{
    return m_d != nullptr;
}

void AudioOutput::clear()
{
    if (!m_d)
        return;
    QMutexLocker locker(&m_d->mutex);
    m_d->ring.clear();
    m_d->framesRendered = 0;
    m_d->hasClock = false;
    m_d->basePts = 0.0;
    m_d->flushRequest.store(true);   // 由渲染线程执行 Stop/Reset，GUI 线程不等设备
}

void AudioOutput::setPaused(bool paused)
{
    m_paused = paused;
    if (m_d)
        m_d->paused.store(paused);
}

void AudioOutput::setVolume(int percent)
{
    m_volume = qBound(0, percent, 100);
    if (m_d) {
        QMutexLocker locker(&m_d->mutex);
        m_d->volume = m_volume;
    }
}

void AudioOutput::setMuted(bool muted)
{
    m_muted = muted;
    if (m_d) {
        QMutexLocker locker(&m_d->mutex);
        m_d->muted = muted;
    }
}

bool AudioOutput::feed(const uint8_t* data, int bytes, double pts, double)
{
    if (!data || bytes <= 0 || !m_d)
        return false;

    Impl* impl = m_d;
    const int bytesPerFrame = impl->frameBytes();
    const int payload = bytes - bytes % bytesPerFrame;
    if (payload <= 0)
        return false;

    QMutexLocker locker(&impl->mutex);
    if (!impl->hasClock) {
        impl->basePts = pts;
        impl->framesRendered = 0;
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

    // 硬上限 1 秒：设备异常不消费时也不能让内存无限增长
    const int cap = impl->sampleRate * bytesPerFrame;
    if (impl->ring.size() > cap)
        impl->ring.remove(0, impl->ring.size() - cap);

    impl->hasClock = true;
    impl->lastPts = pts;
    return true;
}

int AudioOutput::queuedBytes() const
{
    if (!m_d)
        return 0;
    QMutexLocker locker(&m_d->mutex);
    return m_d->ring.size();
}

double AudioOutput::playbackClock() const
{
    if (!m_d)
        return 0.0;
    QMutexLocker locker(&m_d->mutex);
    if (!m_d->hasClock)
        return m_d->lastPts;
    if (m_d->sampleRate <= 0)
        return m_d->lastPts;
    return m_d->basePts + double(m_d->framesRendered) / double(m_d->sampleRate);
}

bool AudioOutput::hasClock() const
{
    if (!m_d)
        return false;
    QMutexLocker locker(&m_d->mutex);
    return m_d->hasClock;
}
