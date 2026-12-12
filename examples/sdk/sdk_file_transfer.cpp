#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/File/FileTransferService.h"
#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

using namespace sc;
using namespace sc::sdk;
using namespace sc::filetransfer;

Bytes makePayload(std::size_t size) {
    Bytes data(size);
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<std::uint8_t>((i * 17 + 3) % 251);
    }
    return data;
}

void writeFile(const std::filesystem::path& path, const Bytes& data) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(data.data()),
                 static_cast<std::streamsize>(data.size()));
}

bool sameBytes(const std::filesystem::path& path, const Bytes& expected) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return false;
    }
    return Bytes(std::istreambuf_iterator<char>(input),
                 std::istreambuf_iterator<char>()) == expected;
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    const auto stamp = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("sharepanel_file_transfer_example_" + std::to_string(stamp));
    const std::filesystem::path serverDirectory = root / "server-storage";
    std::filesystem::create_directories(serverDirectory);

    GroupServerOptions groupOptions;
    groupOptions.enabled = true;
    groupOptions.databasePath = (root / "groups.sqlite3").string();

    GroupAdminHandle admin;
    auto result = SharePanelSdk::openGroupDatabase(groupOptions, &admin);
    if (!result.ok()) {
        std::cerr << "open group database failed: " << result.message << std::endl;
        return 1;
    }
    GroupInfo group;
    result = admin.createGroup("admin", "admin", "admin1", "secret",
                               "File Group", 0, &group);
    if (!result.ok()) {
        std::cerr << "create group failed: " << result.message << std::endl;
        return 2;
    }

    TcpServerHandle server;
    TcpServerOptions serverOptions;
    serverOptions.port = 19021;
    serverOptions.groupServer = groupOptions;
    result = SharePanelSdk::startTcpServer(serverOptions, &server);
    if (!result.ok()) {
        std::cerr << "start tcp server failed: " << result.message << std::endl;
        return 3;
    }

    const std::string aliceGuid = "guid-file-alice";
    const std::string bobGuid = "guid-file-bob";

    std::function<sdk::Result(const std::string&, const Bytes&)> aliceSend;
    std::function<sdk::Result(const std::string&, const Bytes&)> bobSend;

    FileTransferOptions aliceFileOptions;
    aliceFileOptions.selfGuid = aliceGuid;
    aliceFileOptions.incomingDirectory = root / "alice-incoming";
    aliceFileOptions.outgoingRoot = root / "alice-outgoing";
    aliceFileOptions.chunkSize = 16 * 1024;

    FileTransferOptions bobFileOptions = aliceFileOptions;
    bobFileOptions.selfGuid = bobGuid;
    bobFileOptions.incomingDirectory = root / "bob-incoming";
    bobFileOptions.outgoingRoot = root / "bob-outgoing";

    auto aliceFile = std::make_shared<FileTransferService>(
        aliceFileOptions, [&aliceSend](const std::string& peer, const Bytes& frame) {
            return aliceSend(peer, frame);
        });
    auto bobFile = std::make_shared<FileTransferService>(
        bobFileOptions, [&bobSend](const std::string& peer, const Bytes& frame) {
            return bobSend(peer, frame);
        });

    aliceFile->setEventHandler([](const FileTransferEvent& event) {
        std::cout << "alice file event=" << static_cast<int>(event.type)
                  << " id=" << event.transferId << " bytes="
                  << event.transferredBytes << "/" << event.totalSize
                  << " message=" << event.message << std::endl;
    });
    bobFile->setEventHandler([](const FileTransferEvent& event) {
        std::cout << "bob file event=" << static_cast<int>(event.type)
                  << " id=" << event.transferId << " bytes="
                  << event.transferredBytes << "/" << event.totalSize
                  << " message=" << event.message << std::endl;
    });

    TcpClientOptions aliceOptions;
    aliceOptions.port = serverOptions.port;
    aliceOptions.groupClient.account = "admin1";
    aliceOptions.groupClient.password = "secret";
    aliceOptions.groupClient.guid = aliceGuid;
    aliceOptions.groupClient.name = "Alice";
    aliceOptions.groupClient.sendResultHandler =
        [](bool ok, const std::string& error) {
            std::cout << "alice group send result=" << ok << " error=" << error
                      << std::endl;
        };
    aliceOptions.groupClient.dataMessageHandler =
        [aliceFile](const std::string& sender, const Bytes& wire) {
            std::string error;
            if (!aliceFile->handleFrame(sender, wire, &error) ||
                !error.empty()) {
                std::cout << "alice drop frame from " << sender << " size="
                          << wire.size() << " error=" << error << std::endl;
            }
        };

    TcpClientOptions bobOptions = aliceOptions;
    bobOptions.groupClient.guid = bobGuid;
    bobOptions.groupClient.name = "Bob";
    bobOptions.groupClient.sendResultHandler =
        [](bool ok, const std::string& error) {
            std::cout << "bob group send result=" << ok << " error=" << error
                      << std::endl;
        };
    bobOptions.groupClient.dataMessageHandler =
        [bobFile](const std::string& sender, const Bytes& wire) {
            std::string error;
            if (!bobFile->handleFrame(sender, wire, &error) ||
                !error.empty()) {
                std::cout << "bob drop frame from " << sender << " size="
                          << wire.size() << " error=" << error << std::endl;
            }
        };

    TcpClientHandle alice;
    TcpClientHandle bob;
    result = SharePanelSdk::connectTcpClient(aliceOptions, &alice);
    if (!result.ok()) {
        std::cerr << "connect alice failed: " << result.message << std::endl;
        return 4;
    }
    result = SharePanelSdk::connectTcpClient(bobOptions, &bob);
    if (!result.ok()) {
        std::cerr << "connect bob failed: " << result.message << std::endl;
        return 5;
    }

    aliceSend = [&alice](const std::string&, const Bytes& wire) {
        return alice.send(wire);
    };
    bobSend = [&bob](const std::string&, const Bytes& wire) {
        return bob.send(wire);
    };

    const Bytes pushed = makePayload(70 * 1024);
    const Bytes pulled = makePayload(53 * 1024);
    const auto pushSource = root / "alice-outgoing" / "push-source.bin";
    const auto pullSource = root / "alice-outgoing" / "shared" / "pull-source.bin";
    writeFile(pushSource, pushed);
    writeFile(pullSource, pulled);
    const auto pushDestination =
        root / "bob-incoming" / "received" / "pushed.bin";
    const auto pullDestination = root / "bob-download" / "pulled.bin";

    bool started = false;
    auto starter = new QTimer(&app);
    QObject::connect(starter, &QTimer::timeout, [&]() {
        if (!alice.groupAuthState().authenticated ||
            !bob.groupAuthState().authenticated) {
            return;
        }
        starter->stop();
        started = true;

        std::string pushId;
        auto pushResult = aliceFile->pushFile(bobGuid, pushSource,
                                              "received/pushed.bin", &pushId);
        std::cout << "push started=" << statusName(pushResult.status)
                  << " id=" << pushId << std::endl;

        std::string pullId;
        auto pullResult = bobFile->pullFile(aliceGuid, "shared/pull-source.bin",
                                            pullDestination, &pullId);
        std::cout << "pull started=" << statusName(pullResult.status)
                  << " id=" << pullId << std::endl;
    });
    starter->start(20);

    QTimer::singleShot(6000, [&]() {
        const bool pushOk = sameBytes(pushDestination, pushed);
        const bool pullOk = sameBytes(pullDestination, pulled);
        std::cout << "file transfer example push=" << (pushOk ? "ok" : "failed")
                  << " pull=" << (pullOk ? "ok" : "failed") << std::endl;

        std::size_t relayFiles = 0;
        for (const auto& entry : std::filesystem::directory_iterator(serverDirectory)) {
            if (entry.is_regular_file()) {
                ++relayFiles;
            }
        }
        std::cout << "server stored files=" << relayFiles << std::endl;

        bob.close();
        alice.close();
        server.close();
        admin.close();
        std::error_code error;
        std::filesystem::remove_all(root, error);
        app.quit();
    });

    (void)started;
    return app.exec();
}
