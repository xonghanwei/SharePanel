#include "syncplayer/player/timecode/UdpTimecodeOutput.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

#if defined(_WIN32)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace syncplayer::player {
namespace {

constexpr std::size_t kMaxQueued = 8;
constexpr std::uintptr_t kInvalidSocket = ~std::uintptr_t{0};

#if defined(_WIN32)
using NativeSocket = SOCKET;
#else
using NativeSocket = int;
#endif

void closeSocket(std::uintptr_t socket)
{
    if (socket == kInvalidSocket) {
        return;
    }
#if defined(_WIN32)
    ::closesocket(static_cast<SOCKET>(socket));
#else
    ::close(static_cast<int>(socket));
#endif
}

std::string sanitizeRole(const std::string& role)
{
    std::string out;
    out.reserve(role.size());
    for (const char c : role) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (ok) {
            out.push_back(c);
        }
    }
    return out.empty() ? std::string("unknown") : out;
}

std::string buildPayload(const std::string& role, const TimecodeSample& sample)
{
    const double pts = static_cast<double>(sample.ptsUs) / 1'000'000.0;
    const double fps = sample.frameRate > 0.0 ? sample.frameRate : 0.0;
    const std::string timecode = UdpTimecodeOutput::timecodeText(pts, fps);
    const long long frameIndex =
        fps > 0.0 ? static_cast<long long>(std::llround(pts * fps)) : 0;
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer),
                  "{\"role\":\"%s\",\"fps\":%.3f,\"frameIndex\":%lld,\"ptsUs\":%lld,"
                  "\"timecode\":\"%s\",\"wallMs\":%lld,\"seq\":%llu}",
                  role.c_str(), fps, frameIndex, static_cast<long long>(sample.ptsUs),
                  timecode.c_str(), static_cast<long long>(sample.wallMs),
                  static_cast<unsigned long long>(sample.seq));
    return std::string(buffer);
}

} // namespace

UdpTimecodeOutput::UdpTimecodeOutput(std::string ip, std::uint16_t port)
    : ip_(std::move(ip))
    , port_(port)
{
}

UdpTimecodeOutput::~UdpTimecodeOutput()
{
    stop();
}

bool UdpTimecodeOutput::start(const std::string& role, std::string* error)
{
    stop();
    const auto fail = [error](const std::string& message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };
    if (ip_.empty() || port_ == 0) {
        return fail("未配置 UDP 目标地址或端口");
    }

#if defined(_WIN32)
    WSADATA wsaData{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        return fail("WSAStartup 失败");
    }
    wsaStarted_ = true;
#endif

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port_);
#if defined(_WIN32)
    const unsigned long parsed = ::inet_addr(ip_.c_str());
    if (parsed == INADDR_NONE) {
        return fail("无效的 IPv4 地址: " + ip_);
    }
    address.sin_addr.s_addr = parsed;
#else
    if (::inet_pton(AF_INET, ip_.c_str(), &address.sin_addr) != 1) {
        return fail("无效的 IPv4 地址: " + ip_);
    }
#endif

    const std::uintptr_t socket = static_cast<std::uintptr_t>(
        ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    if (socket == kInvalidSocket) {
        return fail("创建 UDP 套接字失败");
    }
    socket_ = socket;
    std::memcpy(address_, &address, sizeof(address));
    addressLength_ = static_cast<int>(sizeof(address));
    role_ = sanitizeRole(role);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
        stop_ = false;
    }
    running_.store(true);
    worker_ = std::thread(&UdpTimecodeOutput::workerLoop, this);
    return true;
}

void UdpTimecodeOutput::stop()
{
    running_.store(false);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
        queue_.clear();
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    closeSocket(socket_);
    socket_ = kInvalidSocket;
#if defined(_WIN32)
    if (wsaStarted_) {
        ::WSACleanup();
        wsaStarted_ = false;
    }
#endif
}

void UdpTimecodeOutput::submit(const TimecodeSample& sample)
{
    if (!running_.load(std::memory_order_relaxed)) {
        return;
    }
    std::string payload = buildPayload(role_, sample);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_) {
            return;
        }
        if (queue_.size() >= kMaxQueued) {
            queue_.pop_front();
        }
        queue_.push_back(std::move(payload));
    }
    cv_.notify_one();
}

std::string UdpTimecodeOutput::timecodeText(double ptsSeconds, double frameRate)
{
    const double pts = ptsSeconds > 0.0 ? ptsSeconds : 0.0;
    const double fps = frameRate > 0.0 ? frameRate : 0.0;
    const long long wholeSeconds = static_cast<long long>(pts);
    int frames = 0;
    if (fps > 0.0) {
        const double fraction = pts - static_cast<double>(wholeSeconds);
        frames = static_cast<int>(std::floor(std::max(0.0, fraction) * fps));
        const int maxFrames = static_cast<int>(std::ceil(fps)) - 1;
        frames = std::min(std::max(frames, 0), std::max(0, maxFrames));
    }
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%02lld:%02lld:%02lld:%02d",
                  wholeSeconds / 3600, (wholeSeconds / 60) % 60, wholeSeconds % 60,
                  frames);
    return std::string(buffer);
}

void UdpTimecodeOutput::workerLoop()
{
    for (;;) {
        std::string payload;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
            if (stop_ && queue_.empty()) {
                return;
            }
            payload = std::move(queue_.front());
            queue_.pop_front();
        }
        const auto written = ::sendto(
            static_cast<NativeSocket>(socket_), payload.data(),
            static_cast<int>(payload.size()), 0,
            reinterpret_cast<const sockaddr*>(address_), addressLength_);
        (void)written;
    }
}

} // namespace syncplayer::player
