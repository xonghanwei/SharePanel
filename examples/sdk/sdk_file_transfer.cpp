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

void writeTextFile(const std::filesystem::path& path, const std::string& text) {
    writeFile(path, Bytes(text.begin(), text.end()));
}

std::string digestHex(const FileTransferDigest& digest) {
    static const char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        result.push_back(digits[(byte >> 4) & 0x0F]);
        result.push_back(digits[byte & 0x0F]);
    }
    return result;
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

    // Group authentication now resolves the group by client guid and validates
    // account+password+guid, so every client needs its own provisioned account.
    result = admin.createClientAccount(kSuperAdminAccount,
                                       kSuperAdminInitialPassword,
                                       "alice", aliceGuid, group.groupId,
                                       "alice-pass", "Alice", nullptr);
    if (!result.ok()) {
        std::cerr << "create alice client account failed: " << result.message
                  << std::endl;
        return 6;
    }
    result = admin.createClientAccount(kSuperAdminAccount,
                                       kSuperAdminInitialPassword,
                                       "bob", bobGuid, group.groupId,
                                       "bob-pass", "Bob", nullptr);
    if (!result.ok()) {
        std::cerr << "create bob client account failed: " << result.message
                  << std::endl;
        return 7;
    }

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
    aliceOptions.groupClient.account = "alice";
    aliceOptions.groupClient.password = "alice-pass";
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
    bobOptions.groupClient.account = "bob";
    bobOptions.groupClient.password = "bob-pass";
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
    const std::string syncedText = "filetransfer sync example\n";
    const auto pushSource = root / "alice-outgoing" / "push-source.bin";
    const auto pullSource = root / "alice-outgoing" / "shared" / "pull-source.bin";
    // syncFiles() is executed on the target: its outgoing root is the source.
    const auto syncSource = root / "bob-outgoing" / "sync-source.txt";
    writeFile(pushSource, pushed);
    writeFile(pullSource, pulled);
    writeTextFile(syncSource, syncedText);
    const auto pushDestination =
        root / "bob-incoming" / "received" / "pushed.bin";
    const auto pullDestination = root / "bob-download" / "pulled.bin";
    const auto syncDestination =
        root / "bob-incoming" / "synced" / "sync-target.txt";
    const auto mkdirTarget = root / "bob-incoming" / "fs-created";
    const auto deleteTarget = root / "bob-incoming" / "fs-delete-target.txt";
    const auto rmdirTarget = root / "bob-incoming" / "fs-rmdir-target";
    writeTextFile(deleteTarget, "delete me\n");
    writeTextFile(rmdirTarget / "nested.txt", "remove me\n");

    std::size_t requestsCompleted = 0;
    bool requestsOk = true;
    const auto noteRequest = [&](bool ok, const std::string& description) {
        ++requestsCompleted;
        requestsOk = requestsOk && ok;
        std::cout << description << " ok=" << (ok ? "true" : "false") << std::endl;
    };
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

        auto listResult = bobFile->listDirectory(
            aliceGuid, "shared", false,
            [&](const sdk::Result& result,
                const std::vector<FileListEntry>& entries,
                const std::string&) {
                bool ok = result.ok();
                std::cout << "list result=" << statusName(result.status)
                          << " entries=" << entries.size() << std::endl;
                for (const auto& entry : entries) {
                    std::cout << "list entry=" << entry.path
                              << " size=" << entry.size
                              << " sha256=" << (entry.hasSha256
                                                    ? digestHex(entry.sha256)
                                                    : std::string("-"))
                              << std::endl;
                }
                noteRequest(ok, "list");
            },
            nullptr, true);
        std::cout << "list started=" << statusName(listResult.status) << std::endl;
        if (!listResult.ok()) {
            noteRequest(false, "list");
        }

        auto checksumResult = bobFile->requestChecksum(
            aliceGuid, "shared/pull-source.bin", false,
            [&](const sdk::Result& result, const FileTransferDigest& digest,
                bool hasSha256, const std::string&) {
                const bool ok = result.ok() && hasSha256;
                std::cout << "checksum result=" << statusName(result.status)
                          << " sha256=" << (hasSha256 ? digestHex(digest)
                                                      : std::string("-"))
                          << std::endl;
                noteRequest(ok, "checksum");
            });
        std::cout << "checksum started=" << statusName(checksumResult.status)
                  << std::endl;
        if (!checksumResult.ok()) {
            noteRequest(false, "checksum");
        }

        const auto fsHandler = [&](const sdk::Result& result, const std::string&) {
            std::cout << "fs ack result=" << statusName(result.status)
                      << " message=" << result.message << std::endl;
        };
        auto mkdirResult = aliceFile->requestFileSystemAction(
            bobGuid, "fs-created", true, FileSystemAction::Mkdir,
            [&](const sdk::Result& result, const std::string& id) {
                fsHandler(result, id);
                noteRequest(result.ok(), "mkdir");
            });
        std::cout << "mkdir started=" << statusName(mkdirResult.status) << std::endl;
        if (!mkdirResult.ok()) {
            noteRequest(false, "mkdir");
        }

        auto deleteResult = aliceFile->requestFileSystemAction(
            bobGuid, "fs-delete-target.txt", true, FileSystemAction::Delete,
            [&](const sdk::Result& result, const std::string& id) {
                fsHandler(result, id);
                noteRequest(result.ok(), "delete");
            });
        std::cout << "delete started=" << statusName(deleteResult.status) << std::endl;
        if (!deleteResult.ok()) {
            noteRequest(false, "delete");
        }

        auto rmdirResult = aliceFile->requestFileSystemAction(
            bobGuid, "fs-rmdir-target", true, FileSystemAction::Rmdir,
            [&](const sdk::Result& result, const std::string& id) {
                fsHandler(result, id);
                noteRequest(result.ok(), "rmdir");
            });
        std::cout << "rmdir started=" << statusName(rmdirResult.status) << std::endl;
        if (!rmdirResult.ok()) {
            noteRequest(false, "rmdir");
        }

        std::vector<FileSyncItem> syncItems;
        FileSyncItem copyItem;
        copyItem.sourcePath = "sync-source.txt";
        copyItem.targetPath = "synced/sync-target.txt";
        copyItem.action = SyncAction::Copy;
        syncItems.push_back(copyItem);
        auto syncResult = aliceFile->syncFiles(
            bobGuid, syncItems,
            [&](const sdk::Result& result, const std::string&) {
                std::cout << "sync ack result=" << statusName(result.status)
                          << " message=" << result.message << std::endl;
                noteRequest(result.ok(), "sync");
            });
        std::cout << "sync started=" << statusName(syncResult.status) << std::endl;
        if (!syncResult.ok()) {
            noteRequest(false, "sync");
        }
    });
    starter->start(20);

    QTimer::singleShot(6000, [&]() {
        const bool pushOk = sameBytes(pushDestination, pushed);
        const bool pullOk = sameBytes(pullDestination, pulled);
        const Bytes synced(syncedText.begin(), syncedText.end());
        const bool syncOk = sameBytes(syncDestination, synced);
        const bool mkdirOk = std::filesystem::is_directory(mkdirTarget);
        const bool deleteOk = !std::filesystem::exists(deleteTarget);
        const bool rmdirOk = !std::filesystem::exists(rmdirTarget);
        std::cout << "file transfer example push=" << (pushOk ? "ok" : "failed")
                  << " pull=" << (pullOk ? "ok" : "failed")
                  << " sync=" << (syncOk ? "ok" : "failed")
                  << " mkdir=" << (mkdirOk ? "ok" : "failed")
                  << " delete=" << (deleteOk ? "ok" : "failed")
                  << " rmdir=" << (rmdirOk ? "ok" : "failed")
                  << " requests=" << requestsCompleted << "/6"
                  << (requestsOk ? " all-ok" : " with-errors") << std::endl;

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
