#include "syncplayer/sdk/OutputMirror.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
#endif

namespace syncplayer::sdk {
namespace {

std::mutex g_mutex;
MirrorFrame g_snapshot;
bool g_running = false;
std::uint16_t g_port = 0;
std::atomic<bool> g_stop{false};
std::thread g_thread;
SocketHandle g_socket = kInvalidSocket;

void closeSocket(SocketHandle socket)
{
    if (socket == kInvalidSocket) {
        return;
    }
#if defined(_WIN32)
    ::closesocket(socket);
#else
    ::close(socket);
#endif
}

void receiveLoop(std::uint16_t port)
{
    SocketHandle socket = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (socket == kInvalidSocket) {
        return;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        closeSocket(socket);
        return;
    }
#if defined(_WIN32)
    DWORD timeoutMs = 200;
    ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
                 reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
#else
    timeval timeout{};
    timeout.tv_usec = 200 * 1000;
    ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
    g_socket = socket;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_snapshot.listening = true;
    }
    std::uint8_t buffer[1024];
    while (!g_stop.load(std::memory_order_relaxed)) {
        const int received = static_cast<int>(
            ::recvfrom(socket, reinterpret_cast<char*>(buffer), sizeof(buffer), 0,
                       nullptr, nullptr));
        if (received <= 0) {
            continue;
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_snapshot.valid = true;
        ++g_snapshot.packets;
        const std::size_t copyBytes = static_cast<std::size_t>(received) < g_snapshot.head.size()
            ? static_cast<std::size_t>(received)
            : g_snapshot.head.size();
        std::memcpy(g_snapshot.head.data(), buffer, copyBytes);
        g_snapshot.bytes = copyBytes;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_snapshot.listening = false;
    }
    g_socket = kInvalidSocket;
    closeSocket(socket);
}

} // namespace

bool startOutputMirror(std::uint16_t port)
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_running && g_port == port) {
            return g_snapshot.listening;
        }
    }
    stopOutputMirror();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_stop.store(false);
        g_port = port;
        g_snapshot = MirrorFrame{};
        g_running = true;
    }
    g_thread = std::thread([port] { receiveLoop(port); });
    // 等待 receiveLoop 完成 bind；最多 200ms。
    bool listening = false;
    for (int i = 0; i < 20; ++i) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            listening = g_snapshot.listening;
        }
        if (listening) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return listening;
}

void stopOutputMirror()
{
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_running) {
            return;
        }
        g_stop.store(true);
        worker = std::move(g_thread);
        g_running = false;
        g_port = 0;
        g_snapshot.listening = false;
    }
    if (worker.joinable()) {
        worker.join();
    }
}

MirrorFrame outputMirrorSnapshot()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_snapshot;
}

} // namespace syncplayer::sdk
