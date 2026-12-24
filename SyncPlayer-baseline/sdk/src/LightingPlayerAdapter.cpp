#include "syncplayer/sdk/LightingPlayerAdapter.h"

#include "syncplayer/sdk/MonoClock.h"
#include "syncplayer/sdk/OutputMirror.h"
#include "syncplayer/sdk/SdkLog.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(SP_HAVE_ARTNET_SDK)
#  include "ArtNetSdk.h"
#  if defined(_WIN32)
#    include <windows.h>
#  else
#    include <filesystem>
#  endif
#endif

namespace syncplayer::sdk {

struct LightingPlayerAdapter::Impl {
    explicit Impl(LightingOutputConfig outputConfig)
        : config(std::move(outputConfig))
    {
    }

    LightingOutputConfig config;
    protocol::LightingConfig serverConfig;
    bool hasServerConfig = false;
    std::uint16_t frameRateX100 = 3000;
    std::string artrecPath;
    long long lastPositionUs = 0;
    bool playing = false;
    // 最近一次配置输出的失败原因（含 ans_last_error 文本）。
    std::string lastError;
    // 诊断采样节流状态。
    protocol::MonoUs lastStatsLogUs = 0;
    unsigned long long lastPacketsSent = 0;
#if defined(SP_HAVE_ARTNET_SDK)
    ArtNetSdk* sdk = nullptr;
    bool outputsStarted = false;
    // 播放列表是否已按素材目录整体预加载（每个 SDK 实例一次）。
    bool playlistLoaded = false;
    std::set<std::string> playlistFiles;

    // 素材时间码发生器：独立线程按素材帧率逐帧送入 ArtNetSDK。
    // 起播从起始帧开始顺序输出（0,1,2...），不依赖视频呈现帧，
    // 因此主播/分播即使解码起播丢帧，灯光也不会跟着跳帧。
    std::thread clockThread;
    std::mutex clockMutex;
    std::condition_variable clockCv;
    bool clockRun = false;
    bool clockPaused = false;
    long long clockBaseFrame = 0;
    long long clockNextFrame = 0;
    std::chrono::steady_clock::time_point clockAnchor;

    double frameRate() const
    {
        return frameRateX100 > 0 ? frameRateX100 / 100.0 : 25.0;
    }

    long long frameForUs(long long positionUs) const
    {
        return static_cast<long long>(std::llround(positionUs * frameRate() / 1000000.0));
    }

    long long usForFrame(long long frame) const
    {
        return static_cast<long long>(std::llround(frame * 1000000.0 / frameRate()));
    }

    // 送入一帧时间码：顺序推进只发新帧；无该能力时退回逐帧定位。
    bool emitTimecode(long long frame)
    {
        const long long us = usForFrame(frame);
        if (caps.advanceTimecode) {
            return ans_advance_timecode(sdk, us, 0) >= 0;
        }
        return ans_set_timecode(sdk, us, 0) >= 0;
    }

    void clockLoop()
    {
        // 全程持锁：SDK 调用与暂停/停止/诊断互斥，避免跨线程并发访问同一实例。
        std::unique_lock<std::mutex> lock(clockMutex);
        while (clockRun) {
            if (clockPaused) {
                clockCv.wait(lock);
                continue;
            }
            const auto due = clockAnchor +
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(
                        (clockNextFrame - clockBaseFrame) / frameRate()));
            if (clockCv.wait_until(lock, due, [this] { return !clockRun || clockPaused; })) {
                continue;
            }
            // 到期帧逐帧补齐：即使线程被拖慢或起播已晚，也按帧号顺序输出，从不跳过。
            const long long frame = clockNextFrame++;
            if (sdk != nullptr && emitTimecode(frame)) {
                lastPositionUs = usForFrame(frame);
            }
        }
    }

    // firstFrame 为时间码起点帧；startAtMonoUs 为该帧对应的本端单调时钟时刻。
    // 若调用时已晚于该时刻，线程会把落后的帧按顺序补发（不跳帧）。
    void startClock(long long firstFrame, protocol::MonoUs startAtMonoUs)
    {
        stopClock();
        const auto anchor = std::chrono::steady_clock::now() +
            std::chrono::microseconds(static_cast<long long>(startAtMonoUs) -
                                      static_cast<long long>(steadyNowMonoUs()));
        {
            std::lock_guard<std::mutex> lock(clockMutex);
            clockBaseFrame = firstFrame;
            clockNextFrame = firstFrame;
            clockAnchor = anchor;
            clockPaused = false;
            clockRun = true;
            // 起播前清除上一轮的暂停态，否则时间码送进去也不会出帧。
            if (sdk != nullptr && caps.playbackPause) {
                ans_set_playback_paused(sdk, 0);
            }
        }
        clockThread = std::thread([this] { clockLoop(); });
    }

    void stopClock()
    {
        {
            std::lock_guard<std::mutex> lock(clockMutex);
            clockRun = false;
        }
        clockCv.notify_all();
        if (clockThread.joinable()) {
            clockThread.join();
        }
    }

    void pauseClock()
    {
        {
            std::lock_guard<std::mutex> lock(clockMutex);
            clockPaused = true;
            if (sdk != nullptr) {
                (void)ans_pause(sdk);
                if (caps.playbackPause) {
                    ans_set_playback_paused(sdk, 1);
                }
            }
        }
        clockCv.notify_all();
    }

    void resumeClock()
    {
        {
            std::lock_guard<std::mutex> lock(clockMutex);
            if (sdk != nullptr && caps.playbackPause) {
                ans_set_playback_paused(sdk, 0);
            }
            if (!clockRun) {
                return;
            }
            // 从下一帧接着顺序输出，暂停期间不补帧。
            clockBaseFrame = clockNextFrame;
            clockAnchor = std::chrono::steady_clock::now();
            clockPaused = false;
        }
        clockCv.notify_all();
    }

    bool clockRunning()
    {
        std::lock_guard<std::mutex> lock(clockMutex);
        return clockRun;
    }
    // ans_has_capability 探测结果：缺失时按能力降级，不硬失败。
    struct Capabilities {
        bool advanceTimecode = false;
        bool blackout = false;
        bool playbackPause = false;
        bool dmxPortStatus = false;
        bool dmxDegrade = false;
    } caps;
#endif

    // 本地覆盖（DMX512 串口或本地 Art-Net 目标）优先；
    // 服务端 allowLocalOverride=false 时强制使用房间配置。
    bool useLocalOverride() const
    {
        const bool hasLocal = !config.dmxPortName.empty() || !config.targets.empty();
        if (!hasLocal) {
            return false;
        }
        if (!hasServerConfig) {
            return true;
        }
        return serverConfig.allowLocalOverride;
    }

    std::uint16_t effectiveDefaultPort() const
    {
        if (hasServerConfig && !useLocalOverride()) {
            return serverConfig.defaultPort == 0 ? 6454 : serverConfig.defaultPort;
        }
        return config.defaultPort == 0 ? 6454 : config.defaultPort;
    }

    std::uint16_t targetPort(const protocol::LightingTarget& target) const
    {
        return target.port == 0 ? effectiveDefaultPort() : target.port;
    }

#if defined(SP_HAVE_ARTNET_SDK) && defined(_WIN32)
    // 列出目录内所有 .artrec（UTF-8 路径）。旧版 MinGW 的 std::filesystem 不可用，
    // 这里直接用 Win32 文件枚举。
    static std::vector<std::string> listArtrecFiles(const std::string& directory)
    {
        std::vector<std::string> result;
        if (directory.empty()) {
            return result;
        }
        const int length =
            MultiByteToWideChar(CP_UTF8, 0, directory.c_str(), -1, nullptr, 0);
        if (length <= 0) {
            return result;
        }
        std::wstring wide(static_cast<std::size_t>(length), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, directory.c_str(), -1, wide.data(), length);
        wide.resize(static_cast<std::size_t>(length) - 1);
        const std::wstring pattern = wide + L"\\*";
        WIN32_FIND_DATAW data{};
        HANDLE handle = FindFirstFileW(pattern.c_str(), &data);
        if (handle == INVALID_HANDLE_VALUE) {
            return result;
        }
        static const std::wstring suffix = L".artrec";
        do {
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                continue;
            }
            std::wstring name = data.cFileName;
            if (name.size() < suffix.size()) {
                continue;
            }
            std::wstring tail = name.substr(name.size() - suffix.size());
            for (wchar_t& ch : tail) {
                ch = static_cast<wchar_t>(towlower(ch));
            }
            if (tail != suffix) {
                continue;
            }
            const std::wstring full = wide + L"\\" + name;
            const int size =
                WideCharToMultiByte(CP_UTF8, 0, full.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (size <= 0) {
                continue;
            }
            std::string utf8(static_cast<std::size_t>(size), '\0');
            WideCharToMultiByte(CP_UTF8, 0, full.c_str(), -1, utf8.data(), size, nullptr, nullptr);
            utf8.resize(static_cast<std::size_t>(size) - 1);
            result.push_back(utf8);
        } while (FindNextFileW(handle, &data));
        FindClose(handle);
        return result;
    }
#elif defined(SP_HAVE_ARTNET_SDK)
    static std::vector<std::string> listArtrecFiles(const std::string& directory)
    {
        std::vector<std::string> result;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(directory, ec), end;
             !ec && it != end; it.increment(ec)) {
            const std::string path = it->path().u8string();
            std::string lower = path;
            for (char& ch : lower) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            static const std::string suffix = ".artrec";
            if (lower.size() >= suffix.size() &&
                lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0) {
                result.push_back(path);
            }
        }
        return result;
    }
#endif

#if defined(SP_HAVE_ARTNET_SDK)
    void probeCapabilities()
    {
        caps.advanceTimecode = ans_has_capability("advance-timecode") != 0;
        caps.blackout = ans_has_capability("blackout") != 0;
        caps.playbackPause = ans_has_capability("playback-pause") != 0;
        caps.dmxPortStatus = ans_has_capability("dmx-port-status") != 0;
        caps.dmxDegrade = ans_has_capability("dmx-degrade") != 0;
    }

    void blackout()
    {
        if (sdk != nullptr && config.blackoutOnStop && caps.blackout) {
            ans_blackout(sdk);
        }
    }

    // SDK 自带参数边界校验：这里只原样透传错误文本，不做二次包装。
    std::string errorText(const char* api) const
    {
        const char* detail = ans_last_error(sdk);
        if (detail != nullptr && detail[0] != '\0') {
            return detail;
        }
        return std::string(api) + " failed";
    }

    bool addTargets()
    {
        lastError.clear();
        if (useLocalOverride() && !config.dmxPortName.empty()) {
            // 组件 1.4.0 契约：成功返回目标 ID（>0），失败返回 -1。
            if (ans_add_dmx512_target_ex(sdk, config.dmxPortName.c_str(),
                                         config.dmxBaudRate,
                                         config.dmxUniverse) <= 0) {
                lastError = errorText("ans_add_dmx512_target_ex");
                return false;
            }
            return true;
        }
        const std::vector<protocol::LightingTarget>& targets =
            (hasServerConfig && !useLocalOverride()) ? serverConfig.targets : config.targets;
        for (const protocol::LightingTarget& target : targets) {
            // 成功返回目标 ID（>0），失败返回 -1。
            if (ans_add_artnet_target(sdk, target.host.c_str(), targetPort(target)) <= 0) {
                lastError = errorText("ans_add_artnet_target");
                return false;
            }
        }
        // 真实目标已全部添加成功，再挂一路本地镜像给 F12 观察。
        // 镜像失败不影响出光：不改变 lastError，也不影响返回值。
        if (config.mirrorEnabled) {
            if (!startOutputMirror(config.mirrorPort)) {
                logMessage(LogLevel::Warning, "Lighting",
                           "输出镜像监听 127.0.0.1 绑定失败，F12 显示不可用，出光不受影响");
            } else if (ans_add_artnet_target(sdk, "127.0.0.1",
                                             static_cast<int>(config.mirrorPort)) <= 0) {
                stopOutputMirror();
                logMessage(LogLevel::Warning, "Lighting",
                           "输出镜像目标添加失败，F12 显示不可用，出光不受影响");
            }
        }
        return true;
    }

    // 素材库整体预加载：目录内所有 .artrec 一次性注册进 SDK 播放列表，
    // 之后按素材名选择即可。目录缺失/为空不视为失败（允许无灯光素材）。
    bool preloadPlaylist()
    {
        if (playlistLoaded) {
            return true;
        }
        ans_playlist_clear(sdk);
        std::vector<std::string> files = listArtrecFiles(config.sourceDirectory);
        std::sort(files.begin(), files.end());
        int added = 0;
        for (const std::string& path : files) {
            if (ans_playlist_add(sdk, path.c_str()) < 0) {
                lastError = errorText("ans_playlist_add");
                return false;
            }
            playlistFiles.insert(path);
            ++added;
        }
        playlistLoaded = true;
        logMessage(LogLevel::Info, "lighting",
                   "playlist preloaded: " + std::to_string(added) + " file(s)");
        return true;
    }

    bool createOutputs()
    {
        if (sdk != nullptr) {
            return preloadPlaylist();
        }
        sdk = ans_create();
        if (sdk == nullptr) {
            return false;
        }
        probeCapabilities();
        // 输出目标完全由配置决定：关闭 SDK 的“无串口时自动 Art-Net 广播”降级。
        if (caps.dmxDegrade) {
            (void)ans_set_dmx_degrade(sdk, nullptr, 0, 0);
        }
        if (!addTargets()) {
            logMessage(LogLevel::Error, "lighting", lastError);
            ans_destroy(sdk);
            sdk = nullptr;
            return false;
        }
        if (ans_start_outputs(sdk) != 0) {
            lastError = errorText("ans_start_outputs");
            ans_destroy(sdk);
            sdk = nullptr;
            return false;
        }
        outputsStarted = true;
        return preloadPlaylist();
    }

    void destroyOutputs()
    {
        // 先停时间码线程，确保后续销毁 SDK 时没有并发调用。
        stopClock();
        // 镜像只服务 F12 显示，先于 SDK 收尾关闭，不影响出光。
        stopOutputMirror();
        if (sdk == nullptr) {
            return;
        }
        blackout();
        ans_stop_outputs(sdk);
        ans_destroy(sdk);
        sdk = nullptr;
        outputsStarted = false;
        playlistLoaded = false;
        playlistFiles.clear();
    }

    bool rebuildAndRestore()
    {
        const bool wasPlaying = playing;
        long long resumeFrame = 0;
        {
            std::lock_guard<std::mutex> lock(clockMutex);
            resumeFrame = clockNextFrame;
        }
        destroyOutputs();
        if (!createOutputs()) {
            return false;
        }
        if (!artrecPath.empty()) {
            if (ans_open_recording(sdk, artrecPath.c_str()) != 0) {
                return false;
            }
            AnsPlaybackInfo info{};
            if (ans_playback_info(sdk, &info) == 0 && info.frameRateX100 > 0) {
                frameRateX100 = static_cast<std::uint16_t>(info.frameRateX100);
            }
            ans_set_timecode_offset(sdk, 0);
            // 恢复位置只定位不输出，避免重建输出时提前出帧。
            if (ans_seek_us(sdk, lastPositionUs) != 0) {
                return false;
            }
        }
        if (!wasPlaying) {
            if (caps.playbackPause) {
                ans_set_playback_paused(sdk, 1);
            }
            return true;
        }
        if (caps.playbackPause) {
            ans_set_playback_paused(sdk, 0);
        }
        // 输出重建后从下一帧继续顺序推进。
        startClock(resumeFrame, steadyNowMonoUs());
        return true;
    }
#else
    bool createOutputs() { return true; }
    void destroyOutputs() {}
    bool rebuildAndRestore() { return true; }
#endif
};

LightingPlayerAdapter::LightingPlayerAdapter(LightingOutputConfig config)
    : impl_(std::make_unique<Impl>(std::move(config)))
{
    (void)impl_->createOutputs();
}

LightingPlayerAdapter::~LightingPlayerAdapter()
{
    impl_->destroyOutputs();
}

bool LightingPlayerAdapter::prepare(const std::string& artrecPath,
                                    protocol::PositionUs startPositionUs)
{
#if defined(SP_HAVE_ARTNET_SDK)
    impl_->stopClock();
    impl_->artrecPath = artrecPath;
    impl_->lastPositionUs = static_cast<long long>(startPositionUs);
    impl_->playing = false;
    if (!impl_->createOutputs() ||
        ans_open_recording(impl_->sdk, artrecPath.c_str()) != 0) {
        return false;
    }
    AnsPlaybackInfo info{};
    if (ans_playback_info(impl_->sdk, &info) == 0 && info.frameRateX100 > 0) {
        impl_->frameRateX100 = static_cast<std::uint16_t>(info.frameRateX100);
    }
    ans_set_timecode_offset(impl_->sdk, 0);
    // Prepare 只预定位、不输出，避免 Scheduled 之前提前出帧。
    return ans_seek_us(impl_->sdk, static_cast<long long>(startPositionUs)) == 0;
#else
    (void)artrecPath;
    (void)startPositionUs;
    return false;
#endif
}

bool LightingPlayerAdapter::selectByName(const std::string& materialName)
{
#if defined(SP_HAVE_ARTNET_SDK)
    impl_->stopClock();
    if (!impl_->createOutputs() || !impl_->preloadPlaylist()) {
        return false;
    }
    if (materialName.empty() ||
        ans_playlist_select_name(impl_->sdk, materialName.c_str()) != 0) {
        impl_->lastError = impl_->errorText("ans_playlist_select_name");
        return false;
    }
    impl_->artrecPath.clear();
    impl_->lastPositionUs = 0;
    impl_->playing = false;
    AnsPlaybackInfo info{};
    if (ans_playback_info(impl_->sdk, &info) == 0 && info.frameRateX100 > 0) {
        impl_->frameRateX100 = static_cast<std::uint16_t>(info.frameRateX100);
    }
    ans_set_timecode_offset(impl_->sdk, 0);
    return ans_seek_us(impl_->sdk, 0) == 0;
#else
    (void)materialName;
    return false;
#endif
}

bool LightingPlayerAdapter::registerFile(const std::string& artrecPath)
{
#if defined(SP_HAVE_ARTNET_SDK)
    if (artrecPath.empty()) {
        return false;
    }
    if (!impl_->createOutputs() || !impl_->preloadPlaylist()) {
        return false;
    }
    if (impl_->playlistFiles.count(artrecPath) != 0) {
        return true;
    }
    if (ans_playlist_add(impl_->sdk, artrecPath.c_str()) < 0) {
        impl_->lastError = impl_->errorText("ans_playlist_add");
        return false;
    }
    impl_->playlistFiles.insert(artrecPath);
    return true;
#else
    (void)artrecPath;
    return false;
#endif
}

bool LightingPlayerAdapter::removeFile(const std::string& artrecPath)
{
#if defined(SP_HAVE_ARTNET_SDK)
    if (artrecPath.empty() || impl_->sdk == nullptr) {
        return true;
    }
    // 播放列表按路径注册；SDK 的按名删除支持完整路径，返回被删索引 / -1。
    if (ans_playlist_remove_name(impl_->sdk, artrecPath.c_str()) < 0) {
        impl_->lastError = impl_->errorText("ans_playlist_remove_name");
        // 条目本就不在列表里视为已达成目标；否则报告失败。
        return impl_->playlistFiles.count(artrecPath) == 0;
    }
    impl_->playlistFiles.erase(artrecPath);
    return true;
#else
    (void)artrecPath;
    return true;
#endif
}

bool LightingPlayerAdapter::configure(const protocol::LightingConfig& config)
{
    if (config.epoch == 0) {
        impl_->hasServerConfig = false;
    } else {
        impl_->serverConfig = config;
        impl_->hasServerConfig = true;
    }
    // 输出目标可能变化，重建底层实例；若已加载灯光则恢复到原位置/播放状态。
    return impl_->rebuildAndRestore();
}

bool LightingPlayerAdapter::start(protocol::PositionUs positionUs,
                                  protocol::MonoUs startAtLocalMonoUs)
{
#if defined(SP_HAVE_ARTNET_SDK)
    if (!impl_->createOutputs()) {
        return false;
    }
    impl_->playing = true;
    // 起播帧由时间码线程按“原定起播时刻”输出：若本端 tick 晚于该时刻，
    // 落后的帧按 0,1,2... 顺序补发，保证主播/分播起播都不跳帧。
    const long long firstFrame = impl_->frameForUs(static_cast<long long>(positionUs));
    impl_->lastPositionUs = impl_->usForFrame(firstFrame);
    impl_->startClock(firstFrame, startAtLocalMonoUs);
    return true;
#else
    (void)positionUs;
    (void)startAtLocalMonoUs;
    return false;
#endif
}

bool LightingPlayerAdapter::pause()
{
#if defined(SP_HAVE_ARTNET_SDK)
    if (!impl_->createOutputs()) {
        return false;
    }
    impl_->playing = false;
    // 时间码线程挂起：停在当前帧，不再出光。
    impl_->pauseClock();
    return true;
#else
    return false;
#endif
}

bool LightingPlayerAdapter::resume()
{
#if defined(SP_HAVE_ARTNET_SDK)
    if (!impl_->createOutputs()) {
        return false;
    }
    impl_->playing = true;
    // 从下一帧继续顺序输出，暂停期间不补帧。
    impl_->resumeClock();
    return true;
#else
    return false;
#endif
}

bool LightingPlayerAdapter::seek(protocol::PositionUs positionUs)
{
#if defined(SP_HAVE_ARTNET_SDK)
    if (!impl_->createOutputs()) {
        return false;
    }
    impl_->stopClock();
    impl_->playing = true;
    const long long frame = impl_->frameForUs(static_cast<long long>(positionUs));
    if (ans_seek_frame(impl_->sdk, frame) != 0) {
        return false;
    }
    impl_->lastPositionUs = impl_->usForFrame(frame);
    impl_->startClock(frame + 1, steadyNowMonoUs());
    return true;
#else
    (void)positionUs;
    return false;
#endif
}

bool LightingPlayerAdapter::stop()
{
#if defined(SP_HAVE_ARTNET_SDK)
    if (!impl_->createOutputs()) {
        return false;
    }
    impl_->stopClock();
    impl_->playing = false;
    ans_stop(impl_->sdk);
    impl_->blackout();
    return true;
#else
    return false;
#endif
}

bool LightingPlayerAdapter::sync(protocol::PositionUs positionUs, bool playing)
{
#if defined(SP_HAVE_ARTNET_SDK)
    if (!impl_->createOutputs()) {
        return false;
    }
    if (!playing) {
        impl_->playing = false;
        impl_->pauseClock();
        return true;
    }
    impl_->playing = true;
    // 播放中由独立时间码线程驱动；时钟未运行时按该位置起播。
    if (!impl_->clockRunning()) {
        return seek(positionUs);
    }
    return true;
#else
    (void)positionUs;
    (void)playing;
    return false;
#endif
}

std::uint16_t LightingPlayerAdapter::frameRateX100() const
{
    return impl_->frameRateX100;
}

void LightingPlayerAdapter::pollDiagnostics(protocol::MonoUs nowMonoUs)
{
#if defined(SP_HAVE_ARTNET_SDK)
    if (impl_->sdk == nullptr || impl_->config.statsLogIntervalUs == 0) {
        return;
    }
    if (impl_->lastStatsLogUs == 0) {
        impl_->lastStatsLogUs = nowMonoUs;
        return;
    }
    if (nowMonoUs >= impl_->lastStatsLogUs &&
        nowMonoUs - impl_->lastStatsLogUs < impl_->config.statsLogIntervalUs) {
        return;
    }
    impl_->lastStatsLogUs = nowMonoUs;

    // 与时间码线程互斥：SDK 实例不允许并发访问。
    std::lock_guard<std::mutex> clockLock(impl_->clockMutex);
    const unsigned long long packets = ans_packets_sent(impl_->sdk);
    const unsigned long long delta =
        packets >= impl_->lastPacketsSent ? packets - impl_->lastPacketsSent : packets;
    impl_->lastPacketsSent = packets;
    std::string statsLine = "stats packets=" + std::to_string(packets) + " (+"
        + std::to_string(delta) + ")";

    if (impl_->caps.dmxPortStatus) {
        const int ports = ans_dmx_port_status(impl_->sdk, 0, nullptr);
        statsLine += " dmxPorts=" + std::to_string(ports < 0 ? 0 : ports);
        for (int index = 0; index < ports && index < 8; ++index) {
            AnsDmxPortStatus status{};
            if (ans_dmx_port_status(impl_->sdk, index, &status) == 0) {
                char detail[128] = {};
                std::snprintf(detail, sizeof(detail),
                              " [%s open=%d frames=%lld universe=%d]",
                              status.port, status.open, status.framesSent,
                              status.boundUniverse);
                statsLine += detail;
            }
        }
    }
    if (impl_->caps.dmxDegrade) {
        int degraded[16] = {};
        const int count = ans_dmx_degraded_universes(impl_->sdk, degraded, 16);
        statsLine += " degradedUniverses=" + std::to_string(count < 0 ? 0 : count);
    }
    logMessage(LogLevel::Info, "lighting", statsLine);
#else
    (void)nowMonoUs;
#endif
}

std::string LightingPlayerAdapter::lastError() const
{
    return impl_->lastError;
}

std::string LightingPlayerAdapter::sdkVersion()
{
#if defined(SP_HAVE_ARTNET_SDK)
    const char* version = ans_version();
    return version != nullptr ? version : "";
#else
    return "unavailable";
#endif
}

} // namespace syncplayer::sdk

