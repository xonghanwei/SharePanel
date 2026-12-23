// Minimal server side usage of the SharePanel server SDK.
//
// The server SDK owns the group database and the transport listeners; the
// client SDK has no access to any of these entry points.

#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>

#include "SharePanel/SDK/SharePanelServerSdk.h"

namespace {

using namespace sc::sdk;

void sleepMs(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

} // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    SharePanelServerSdk::setLogSink(
        [](LogLevel level, const std::string& component,
           const std::string& message) {
            std::cout << "[" << logLevelName(level) << "] " << component << ": "
                      << message << std::endl;
        });

    GroupServerOptions groupOptions;
    groupOptions.enabled = true;
    groupOptions.databasePath = "sharepanel_server_quickstart.sqlite3";

    GroupAdminHandle admin;
    const auto opened = SharePanelServerSdk::openGroupDatabase(groupOptions, &admin);
    if (!opened.ok()) {
        std::cerr << "group database failed: " << opened.message << std::endl;
        return 1;
    }
    std::cout << "super admin authenticated: "
              << (admin.authenticateSuperAdmin("admin", "admin").ok()
                      ? "yes"
                      : "no")
              << std::endl;

    TcpServerOptions tcpOptions;
    tcpOptions.port = 19561;
    tcpOptions.dataHandler = [](std::uint64_t clientId, const sc::Bytes& payload) {
        std::cout << "client " << clientId << " sent " << payload.size()
                  << " bytes" << std::endl;
    };

    TcpServerHandle tcpServer;
    const auto tcpStarted =
        SharePanelServerSdk::startTcpServer(tcpOptions, &tcpServer);
    if (!tcpStarted.ok()) {
        std::cerr << "tcp server failed: " << tcpStarted.message << std::endl;
        return 1;
    }

    UdpServerOptions udpOptions;
    udpOptions.port = 19562;
    ServerHandle udpServer;
    const auto udpStarted =
        SharePanelServerSdk::startUdpServer(udpOptions, &udpServer);
    if (!udpStarted.ok()) {
        std::cerr << "udp server failed: " << udpStarted.message << std::endl;
        return 1;
    }

    std::cout << "listening on tcp " << tcpOptions.port << " and udp "
              << udpOptions.port << std::endl;

    sleepMs(3000);

    udpServer.stop();
    tcpServer.close();
    admin.close();
    return 0;
}
