// Minimal client side usage of the SharePanel client SDK.
//
// The client SDK only exposes client entry points: it connects to a running
// SharePanel server, publishes payloads and optionally joins a managed group
// with the account / guid / password triple.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>

#include "SharePanel/SDK/SharePanelClientSdk.h"

namespace {

using namespace sc::sdk;

void sleepMs(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

} // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    SharePanelClientSdk::setLogSink(
        [](LogLevel level, const std::string& component,
           const std::string& message) {
            std::cout << "[" << logLevelName(level) << "] " << component << ": "
                      << message << std::endl;
        });

    const std::string host = "127.0.0.1";
    const std::uint16_t port = 19561;

    TcpClientOptions options;
    options.host = host;
    options.port = port;
    options.groupClient.guid = "guid-quickstart";
    options.groupClient.name = "quickstart";
    options.groupClient.account = "quickstart";
    options.groupClient.password = "quickstart";
    options.groupClient.authHandler = [](bool ok, std::uint32_t groupId,
                                         const std::string& error) {
        std::cout << "group auth ok=" << (ok ? "true" : "false")
                  << " groupId=" << groupId << " error=" << error << std::endl;
    };

    std::atomic<int> received{0};
    options.dataHandler = [&received](std::uint64_t, const sc::Bytes& payload) {
        ++received;
        std::cout << "received " << payload.size() << " bytes" << std::endl;
    };

    TcpClientHandle client;
    const auto result = SharePanelClientSdk::connectTcpClient(options, &client);
    if (!result.ok()) {
        std::cerr << "connect failed: " << statusName(result.status) << ": "
                  << result.message << std::endl;
        return 1;
    }

    std::cout << "connected to " << host << ":" << port << std::endl;

    const auto published =
        client.send(SharePanelClientSdk::makePayload(std::string("hello")));
    if (!published.ok()) {
        std::cerr << "publish failed: " << published.message << std::endl;
    }

    sleepMs(500);
    std::cout << "received frames: " << received.load() << std::endl;

    client.close();
    return 0;
}
