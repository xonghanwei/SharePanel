#include "file_transfer_tests.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "SharePanel/File/FileBlockCodec.h"
#include "SharePanel/File/FileTransferProtocol.h"
#include "SharePanel/File/FileTransferService.h"
#include "SharePanel/File/MqttFileBroadcast.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Net/CloudTransports.h"

namespace sc {
namespace tests {
namespace {

using namespace filetransfer;

class TempDirGuard {
public:
    explicit TempDirGuard(const std::string& prefix) {
        const auto stamp = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        path_ = std::filesystem::temp_directory_path() /
                (prefix + "_" + std::to_string(stamp));
        std::filesystem::create_directories(path_);
    }

    ~TempDirGuard() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    std::filesystem::path path() const { return path_; }

private:
    std::filesystem::path path_;
};

struct RelayFrame {
    std::string senderGuid;
    std::string targetGuid;
    Bytes frame;
};

struct BroadcastFrame {
    std::string topic;
    Bytes frame;
};

class MemoryRelay {
public:
    FileTransferSendHandler handlerFor(const std::string& senderGuid) {
        return [this, senderGuid](const std::string& targetGuid,
                                  const Bytes& frame) -> sdk::Result {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push_back(RelayFrame{senderGuid, targetGuid, frame});
            return {};
        };
    }

    bool empty() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.empty();
    }

    RelayFrame pop() {
        std::lock_guard<std::mutex> lock(mutex_);
        assert(!queue_.empty());
        RelayFrame frame = std::move(queue_.front());
        queue_.pop_front();
        return frame;
    }

private:
    mutable std::mutex mutex_;
    std::deque<RelayFrame> queue_;
};

class EventLog {
public:
    void install(FileTransferService& service) {
        service.setEventHandler([this](const FileTransferEvent& event) {
            std::lock_guard<std::mutex> lock(mutex_);
            events_.push_back(event);
        });
    }

    bool has(const std::string& transferId, EventType type) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::any_of(events_.begin(), events_.end(),
                           [&](const FileTransferEvent& event) {
                               return event.transferId == transferId &&
                                      event.type == type;
                           });
    }

    std::size_t count(EventType type) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::count_if(events_.begin(), events_.end(),
                             [type](const FileTransferEvent& event) {
                                 return event.type == type;
                             });
    }

private:
    mutable std::mutex mutex_;
    std::vector<FileTransferEvent> events_;
};

Bytes makeBytes(std::size_t size) {
    Bytes data(size);
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<std::uint8_t>((i * 37 + 11) % 251);
    }
    return data;
}

void writeBytes(const std::filesystem::path& path, const Bytes& data) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    assert(output);
    output.write(reinterpret_cast<const char*>(data.data()),
                 static_cast<std::streamsize>(data.size()));
}

Bytes readBytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    assert(input);
    return Bytes(std::istreambuf_iterator<char>(input),
                 std::istreambuf_iterator<char>());
}

void pumpUntilIdle(MemoryRelay& relay,
                   FileTransferService& a,
                   FileTransferService& b,
                   const std::string& guidA) {
    std::size_t delivered = 0;
    while (!relay.empty() && delivered < 100000) {
        RelayFrame frame = relay.pop();
        std::string error;
        const bool consumed = frame.targetGuid == guidA
                                  ? a.handleFrame(frame.senderGuid, frame.frame, &error)
                                  : b.handleFrame(frame.senderGuid, frame.frame, &error);
        assert(consumed);
        if (!error.empty()) {
            std::cerr << "pumpUntilIdle error: " << error
                      << " sender=" << frame.senderGuid
                      << " target=" << frame.targetGuid
                      << " frameBytes=" << frame.frame.size() << std::endl;
        }
        assert(error.empty());
        ++delivered;
    }
    assert(delivered < 100000);
}

Bytes relayThroughGroupServer(const RelayFrame& frame) {
    GroupDataRouting request;
    Bytes body;
    assert(decodeGroupDataMessage(frame.frame, &request, &body));
    assert(request.kind == kGroupDataSendRequest);
    assert(request.guid == frame.senderGuid);
    assert(request.targetGuid == frame.targetGuid);

    GroupDataRouting deliver;
    deliver.kind = kGroupDataDeliver;
    deliver.requestId = request.requestId;
    deliver.senderGuid = frame.senderGuid;
    deliver.targetGuid = frame.targetGuid;
    deliver.application = request.application;

    Bytes wire;
    assert(buildGroupDataMessage(deliver, body, &wire));
    return wire;
}

void pumpThroughGroupServer(MemoryRelay& relay,
                            FileTransferService& a,
                            FileTransferService& b,
                            const std::string& guidA) {
    std::size_t delivered = 0;
    while (!relay.empty() && delivered < 100000) {
        RelayFrame frame = relay.pop();
        const Bytes wire = relayThroughGroupServer(frame);
        std::string error;
        const bool consumed = frame.targetGuid == guidA
                                  ? a.handleFrame(frame.senderGuid, wire, &error)
                                  : b.handleFrame(frame.senderGuid, wire, &error);
        assert(consumed);
        if (!error.empty()) {
            std::cerr << "pumpThroughGroupServer error: " << error
                      << " sender=" << frame.senderGuid
                      << " target=" << frame.targetGuid
                      << " frameBytes=" << wire.size() << std::endl;
        }
        assert(error.empty());
        ++delivered;
    }
    assert(delivered < 100000);
}

void testFileBlockCodec() {
    assert(FileBlockCodec::blockCountFor(6000, 2048) == 3);
    assert(FileBlockCodec::blockCountFor(0, 2048) == 0);
    assert(FileBlockCodec::blockCountFor(6000, 0) == 0);

    Bytes payload(6000);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>(i % 251);
    }

    FileBlockEnvelope envelope;
    envelope.header.fileId.fill(0x11);
    envelope.header.messageType =
        static_cast<std::uint8_t>(filetransfer::MessageType::Data);
    envelope.header.transferFlags = TransferFlagPush;
    envelope.header.checksumMethod = BlockChecksumMethod::Crc32C;
    envelope.header.totalSize = payload.size();
    envelope.header.chunkSize = 2048;
    envelope.header.totalBlocks = 3;
    envelope.header.sequence = 0;
    envelope.header.fileDigest.fill(0x22);
    envelope.header.path = "shared/payload.bin";
    envelope.payload = payload;

    for (std::uint32_t index = 0; index < 3; ++index) {
        const std::uint64_t offset = static_cast<std::uint64_t>(index) * 2048;
        const std::size_t length =
            std::min<std::size_t>(2048, payload.size() - offset);
        const Bytes block(payload.begin() + static_cast<std::ptrdiff_t>(offset),
                          payload.begin() +
                              static_cast<std::ptrdiff_t>(offset + length));
        FileBlockDescriptor descriptor;
        descriptor.index = index;
        descriptor.offset = offset;
        descriptor.length = length;
        descriptor.checksum =
            FileBlockCodec::checksum(block, BlockChecksumMethod::Crc32C);
        envelope.descriptors.push_back(descriptor);
    }

    FileBlockHeader headerOnly = envelope.header;
    headerOnly.blockCount = 0;
    headerOnly.totalBlocks = 0;
    Bytes headerWire;
    std::string error;
    headerWire = FileBlockCodec::encodeHeader(headerOnly, &error);
    assert(!headerWire.empty());
    FileBlockHeader decodedHeader;
    assert(FileBlockCodec::decodeHeader(
        headerWire, &decodedHeader, &error));
    assert(error.empty());
    assert(decodedHeader.path == headerOnly.path);
    assert(decodedHeader.fileId == headerOnly.fileId);

    const Bytes wire = FileBlockCodec::encode(envelope, &error);
    assert(!wire.empty());
    assert(error.empty());
    FileBlockEnvelope decoded;
    assert(FileBlockCodec::decode(wire, &decoded, &error));
    assert(error.empty());
    assert(decoded.header.fileId == envelope.header.fileId);
    assert(decoded.header.totalSize == envelope.header.totalSize);
    assert(decoded.header.chunkSize == envelope.header.chunkSize);
    assert(decoded.header.totalBlocks == 3);
    assert(decoded.descriptors.size() == 3);
    assert(decoded.payload == payload);
    for (std::size_t i = 0; i < decoded.descriptors.size(); ++i) {
        assert(decoded.descriptors[i].index == i);
        assert(decoded.descriptors[i].offset == i * 2048);
        assert(decoded.descriptors[i].checksum ==
               envelope.descriptors[i].checksum);
    }

    FileBlockDescriptor singleDescriptor;
    const Bytes singleWire = FileBlockCodec::encodeBlock(
        0, 0, Bytes{'a', 'b', 'c'}, BlockChecksumMethod::Crc32C,
        &singleDescriptor, &error);
    assert(!singleWire.empty());
    FileBlockDescriptor decodedDescriptor;
    Bytes singleData;
    assert(FileBlockCodec::decodeBlock(
        singleWire, BlockChecksumMethod::Crc32C, &decodedDescriptor,
        &singleData, &error));
    assert((singleData == Bytes{'a', 'b', 'c'}));
    assert(decodedDescriptor.checksum == singleDescriptor.checksum);

    Bytes badHeader = wire;
    badHeader[20] ^= 0xFFu;
    assert(!FileBlockCodec::decode(badHeader, &decoded, &error));

    Bytes badChecksum = wire;
    badChecksum.back() ^= 0xFFu;
    assert(!FileBlockCodec::decode(badChecksum, &decoded, &error));

    Bytes truncated = wire;
    truncated.pop_back();
    assert(!FileBlockCodec::decode(truncated, &decoded, &error));

    const std::uint16_t metadataLength =
        static_cast<std::uint16_t>(wire[60]) |
        static_cast<std::uint16_t>(wire[61] << 8);
    const std::size_t descriptorsOffset =
        kFileBlockHeaderSize + metadataLength;
    Bytes reordered = wire;
    std::swap(reordered[descriptorsOffset + 24],
              reordered[descriptorsOffset + kFileBlockDescriptorSize + 24]);
    assert(!FileBlockCodec::decode(reordered, &decoded, &error));
}

void testFullFileProtocolCodec() {
    FileTransferMessage listRequest;
    listRequest.type = filetransfer::MessageType::ListReq;
    listRequest.operation = FileOperation::List;
    listRequest.flags =
        static_cast<std::uint8_t>(TransferFlagWithHash |
                                  TransferFlagWithMtime);
    listRequest.protocolVersion = kFileProtocolVersion;
    listRequest.transferId.fill(0x31);
    listRequest.path = "assets";

    Bytes wire = FileTransferCodec::encode(
        listRequest, "guid-alice", "guid-bob");
    FileTransferMessage decoded;
    std::string error;
    assert(FileTransferCodec::decode(wire, &decoded, &error));
    assert(decoded.type == filetransfer::MessageType::ListReq);
    assert(decoded.operation == FileOperation::List);
    assert(decoded.protocolVersion == kFileProtocolVersion);
    assert((decoded.flags & TransferFlagWithHash) != 0);
    assert((decoded.flags & TransferFlagWithMtime) != 0);
    assert(decoded.path == "assets");

    FileTransferMessage listEnd;
    listEnd.type = filetransfer::MessageType::ListEnd;
    listEnd.operation = FileOperation::List;
    listEnd.transferId = listRequest.transferId;
    listEnd.count = 2;
    listEnd.entries.push_back(FileListEntry{
        "a.txt", 12, 1700000000000ULL, FileBlockDigest{}, true, false, false});
    listEnd.entries.push_back(FileListEntry{
        "b.bin", 34, 1700000001000ULL, FileBlockDigest{}, false, false,
        false});

    wire = FileTransferCodec::encode(listEnd, "guid-bob", "guid-alice");
    assert(FileTransferCodec::decode(wire, &decoded, &error));
    assert(decoded.type == filetransfer::MessageType::ListEnd);
    assert(decoded.count == 2);
    assert(decoded.entries.size() == 2);
    assert(decoded.entries[0].path == "a.txt");
    assert(decoded.entries[0].size == 12);
    assert(decoded.entries[0].mtimeMs == 1700000000000ULL);
    assert(decoded.entries[0].hasSha256);
    assert(decoded.entries[1].path == "b.bin");

    FileTransferMessage syncRequest;
    syncRequest.type = filetransfer::MessageType::SyncReq;
    syncRequest.operation = FileOperation::SyncPush;
    syncRequest.flags = static_cast<std::uint8_t>(
        TransferFlagRecursive | TransferFlagWithHash);
    syncRequest.transferId.fill(0x47);
    syncRequest.path = "assets";
    syncRequest.syncItems.push_back(FileSyncItem{
        "assets/a.txt", "remote/a.txt", 12, 1700000000000ULL,
        FileBlockDigest{}, true, SyncAction::Copy});
    syncRequest.syncItems.push_back(FileSyncItem{
        "assets/old.txt", "remote/old.txt", 0, 0, FileBlockDigest{},
        false, SyncAction::Delete});
    syncRequest.syncItems.push_back(FileSyncItem{
        "assets/empty", "remote/empty", 0, 0, FileBlockDigest{},
        false, SyncAction::Rmdir});

    wire = FileTransferCodec::encode(
        syncRequest, "guid-alice", "guid-bob");
    assert(FileTransferCodec::decode(wire, &decoded, &error));
    assert(decoded.type == filetransfer::MessageType::SyncReq);
    assert(decoded.operation == FileOperation::SyncPush);
    assert(decoded.syncItems.size() == 3);
    assert(decoded.syncItems[0].sourcePath == "assets/a.txt");
    assert(decoded.syncItems[0].action == SyncAction::Copy);
    assert(decoded.syncItems[1].action == SyncAction::Delete);
    assert(decoded.syncItems[2].action == SyncAction::Rmdir);

    FileTransferMessage deleteRequest;
    deleteRequest.type = filetransfer::MessageType::Delete;
    deleteRequest.operation = FileOperation::Delete;
    deleteRequest.transferId.fill(0x58);
    deleteRequest.path = "remote/stale.txt";
    wire = FileTransferCodec::encode(
        deleteRequest, "guid-alice", "guid-bob");
    assert(FileTransferCodec::decode(wire, &decoded, &error));
    assert(decoded.type == filetransfer::MessageType::Delete);
    assert(decoded.operation == FileOperation::Delete);
    assert(decoded.path == "remote/stale.txt");

    FileTransferMessage rmdirRequest = deleteRequest;
    rmdirRequest.type = filetransfer::MessageType::Rmdir;
    rmdirRequest.operation = FileOperation::Rmdir;
    rmdirRequest.path = "remote/empty";
    wire = FileTransferCodec::encode(
        rmdirRequest, "guid-alice", "guid-bob");
    assert(FileTransferCodec::decode(wire, &decoded, &error));
    assert(decoded.type == filetransfer::MessageType::Rmdir);
    assert(decoded.operation == FileOperation::Rmdir);
    assert(decoded.path == "remote/empty");
}

void testFileTransferCodec() {
    FileTransferMessage message;
    message.type = filetransfer::MessageType::Data;
    message.flags = TransferFlagPull;
    message.code = 0;
    message.transferId.fill(0xA5);
    message.totalSize = 6000;
    message.offset = 2048;
    message.length = 7;
    message.sequence = 2;
    message.chunkSize = 1024;
    message.sha256.fill(0x5A);
    message.path = "shared/payload.bin";
    message.payload = Bytes{'a', 'b', 'c', 'd', 'e', 'f', 'g'};
    message.crc32 = 0;

    const Bytes wire =
        FileTransferCodec::encode(message, "guid-alice", "guid-bob");
    assert(!wire.empty());
    assert(FileTransferCodec::isFileTransferMessage(wire));

    GroupDataRouting routing;
    Bytes routedBody;
    assert(decodeGroupDataMessage(wire, &routing, &routedBody));
    assert(routing.kind == kGroupDataSendRequest);
    assert(routing.guid == "guid-alice");
    assert(routing.targetGuid == "guid-bob");
    FileBlockEnvelope routedEnvelope;
    std::string routedError;
    assert(FileBlockCodec::decode(
        routedBody, &routedEnvelope, &routedError));
    assert(routedError.empty());
    assert(routedEnvelope.payload == message.payload);

    FileTransferMessage decoded;
    std::string error;
    const bool decodedOk = FileTransferCodec::decode(wire, &decoded, &error);
    if (!decodedOk) {
        std::cerr << "file transfer codec decode failed: " << error << std::endl;
    }
    assert(decodedOk);
    assert(error.empty());
    assert(decoded.type == filetransfer::MessageType::Data);
    assert(decoded.flags == TransferFlagPull);
    assert(decoded.transferId == message.transferId);
    assert(decoded.totalSize == message.totalSize);
    assert(decoded.offset == message.offset);
    assert(decoded.length == message.length);
    assert(decoded.sequence == message.sequence);
    assert(decoded.chunkSize == message.chunkSize);
    assert(decoded.sha256 == message.sha256);
    assert(decoded.path == message.path);
    assert(decoded.payload == message.payload);
    assert(decoded.crc32 != 0);

    assert(FileTransferCodec::transferIdToString(decoded.transferId).size() == 32);
    FileTransferId reparsed{};
    assert(FileTransferCodec::transferIdFromString(
        FileTransferCodec::transferIdToString(decoded.transferId), &reparsed));
    assert(reparsed == decoded.transferId);

    Bytes badHeader = wire;
    badHeader[20] ^= 0xFFu;
    assert(!FileTransferCodec::decode(badHeader, &decoded, &error));

    Bytes badPayload = wire;
    badPayload.back() ^= 0xFFu;
    assert(!FileTransferCodec::decode(badPayload, &decoded, &error));

    Bytes badLength = wire;
    badLength.push_back(0);
    assert(!FileTransferCodec::decode(badLength, &decoded, &error));

    Bytes notMessage = wire;
    notMessage[0] = 'X';
    assert(!FileTransferCodec::isFileTransferMessage(notMessage));
}

void testPushFlow() {
    TempDirGuard temp("sharepanel_file_push_tests");
    const std::string guidA = "guid-file-a";
    const std::string guidB = "guid-file-b";

    MemoryRelay relay;
    EventLog logA;
    EventLog logB;

    FileTransferOptions optionsA;
    optionsA.selfGuid = guidA;
    optionsA.incomingDirectory = temp.path() / "a-incoming";
    optionsA.outgoingRoot = temp.path() / "a-outgoing";
    optionsA.chunkSize = 512;

    FileTransferOptions optionsB = optionsA;
    optionsB.selfGuid = guidB;
    optionsB.incomingDirectory = temp.path() / "b-incoming";
    optionsB.outgoingRoot = temp.path() / "b-outgoing";

    FileTransferService a(optionsA, relay.handlerFor(guidA));
    FileTransferService b(optionsB, relay.handlerFor(guidB));
    logA.install(a);
    logB.install(b);

    const Bytes source = makeBytes(2701);
    const auto sourcePath = temp.path() / "source.bin";
    writeBytes(sourcePath, source);

    std::string transferId;
    const auto start = a.pushFile(guidB, sourcePath, "nested/destination.bin",
                                  &transferId);
    assert(start.ok());
    assert(!transferId.empty());
    assert(!relay.empty());

    pumpUntilIdle(relay, a, b, guidA);

    const auto receivedPath =
        temp.path() / "b-incoming" / "nested" / "destination.bin";
    assert(std::filesystem::is_regular_file(receivedPath));
    assert(readBytes(receivedPath) == source);
    assert(!std::filesystem::exists(receivedPath.string() + ".part"));

    assert(a.activeTransferCount() == 0);
    assert(b.activeTransferCount() == 0);
    assert(a.stats().completed == 1);
    assert(b.stats().completed == 1);
    assert(a.stats().failed == 0);
    assert(b.stats().failed == 0);
    assert(logA.has(transferId, EventType::Completed));
    assert(logB.has(transferId, EventType::Completed));

    const auto rejected = a.pushFile(guidB, sourcePath, "../escape.bin", nullptr);
    assert(rejected.status == sdk::Status::InvalidArgument);
}

void testPullFlow() {
    TempDirGuard temp("sharepanel_file_pull_tests");
    const std::string guidA = "guid-file-a";
    const std::string guidB = "guid-file-b";

    MemoryRelay relay;
    EventLog logA;
    EventLog logB;

    FileTransferOptions optionsA;
    optionsA.selfGuid = guidA;
    optionsA.incomingDirectory = temp.path() / "a-incoming";
    optionsA.outgoingRoot = temp.path() / "a-outgoing";
    optionsA.chunkSize = 333;

    FileTransferOptions optionsB = optionsA;
    optionsB.selfGuid = guidB;
    optionsB.incomingDirectory = temp.path() / "b-incoming";
    optionsB.outgoingRoot = temp.path() / "b-outgoing";

    FileTransferService a(optionsA, relay.handlerFor(guidA));
    FileTransferService b(optionsB, relay.handlerFor(guidB));
    logA.install(a);
    logB.install(b);

    const Bytes source = makeBytes(1823);
    const auto sourcePath = temp.path() / "a-outgoing" / "shared" / "pull.bin";
    writeBytes(sourcePath, source);

    const auto destination = temp.path() / "b-download" / "downloaded.bin";
    std::string transferId;
    const auto start = b.pullFile(guidA, "shared/pull.bin", destination,
                                  &transferId);
    assert(start.ok());
    assert(!transferId.empty());

    pumpUntilIdle(relay, a, b, guidA);

    assert(std::filesystem::is_regular_file(destination));
    assert(readBytes(destination) == source);
    const auto destinationPermissions = std::filesystem::status(destination).permissions();
    assert((destinationPermissions &
            (std::filesystem::perms::owner_exec |
             std::filesystem::perms::group_exec |
             std::filesystem::perms::others_exec)) ==
           std::filesystem::perms::none);
    assert(a.activeTransferCount() == 0);
    assert(b.activeTransferCount() == 0);
    assert(a.stats().completed == 1);
    assert(b.stats().completed == 1);
    assert(logA.has(transferId, EventType::Completed));
    assert(logB.has(transferId, EventType::Completed));
}

void testGroupServerDeliveredFrames() {
    TempDirGuard temp("sharepanel_file_group_deliver_tests");
    const std::string guidA = "guid-file-a";
    const std::string guidB = "guid-file-b";

    MemoryRelay relay;
    EventLog logA;
    EventLog logB;

    FileTransferOptions optionsA;
    optionsA.selfGuid = guidA;
    optionsA.incomingDirectory = temp.path() / "a-incoming";
    optionsA.outgoingRoot = temp.path() / "a-outgoing";
    optionsA.chunkSize = 317;

    FileTransferOptions optionsB = optionsA;
    optionsB.selfGuid = guidB;
    optionsB.incomingDirectory = temp.path() / "b-incoming";
    optionsB.outgoingRoot = temp.path() / "b-outgoing";

    FileTransferService a(optionsA, relay.handlerFor(guidA));
    FileTransferService b(optionsB, relay.handlerFor(guidB));
    logA.install(a);
    logB.install(b);

    const Bytes source = makeBytes(913);
    const auto sourcePath = temp.path() / "a-outgoing" / "shared" / "relayed.bin";
    writeBytes(sourcePath, source);
    const auto destination = temp.path() / "b-download" / "relayed.bin";

    std::string transferId;
    const auto start = b.pullFile(guidA, "shared/relayed.bin", destination,
                                  &transferId);
    assert(start.ok());
    assert(!transferId.empty());
    assert(!relay.empty());

    pumpThroughGroupServer(relay, a, b, guidA);

    assert(std::filesystem::is_regular_file(destination));
    assert(readBytes(destination) == source);
    assert(a.activeTransferCount() == 0);
    assert(b.activeTransferCount() == 0);
    assert(a.stats().completed == 1);
    assert(b.stats().completed == 1);
    assert(logA.has(transferId, EventType::Completed));
    assert(logB.has(transferId, EventType::Completed));
}

void testRelayDoesNotStoreFiles() {
    TempDirGuard temp("sharepanel_file_relay_tests");
    const auto relayDirectory = temp.path() / "server";
    std::filesystem::create_directories(relayDirectory);

    MemoryRelay relay;
    FileTransferOptions optionsA;
    optionsA.selfGuid = "guid-a";
    optionsA.chunkSize = 256;
    optionsA.incomingDirectory = temp.path() / "client-incoming";
    optionsA.outgoingRoot = temp.path() / "client-outgoing";

    FileTransferOptions optionsB = optionsA;
    optionsB.selfGuid = "guid-b";

    FileTransferService a(optionsA, relay.handlerFor("guid-a"));
    FileTransferService b(optionsB, relay.handlerFor("guid-b"));

    const Bytes payload = makeBytes(777);
    const auto sourcePath = temp.path() / "client-outgoing" / "source.bin";
    writeBytes(sourcePath, payload);
    const auto start = a.pushFile("guid-b", sourcePath, "copy.bin", nullptr);
    assert(start.ok());
    pumpUntilIdle(relay, a, b, "guid-a");

    std::size_t relayFiles = 0;
    for (const auto& entry : std::filesystem::directory_iterator(relayDirectory)) {
        if (entry.is_regular_file()) {
            ++relayFiles;
        }
    }
    assert(relayFiles == 0);
    assert(std::filesystem::is_regular_file(
        temp.path() / "client-incoming" / "copy.bin"));
}

void testChecksumRequest() {
    TempDirGuard temp("sharepanel_file_checksum_tests");
    const std::string guidA = "guid-checksum-a";
    const std::string guidB = "guid-checksum-b";

    MemoryRelay relay;
    FileTransferOptions optionsA;
    optionsA.selfGuid = guidA;
    optionsA.incomingDirectory = temp.path() / "a-incoming";
    optionsA.outgoingRoot = temp.path() / "a-outgoing";

    FileTransferOptions optionsB = optionsA;
    optionsB.selfGuid = guidB;
    optionsB.incomingDirectory = temp.path() / "b-incoming";
    optionsB.outgoingRoot = temp.path() / "b-outgoing";

    FileTransferService a(optionsA, relay.handlerFor(guidA));
    FileTransferService b(optionsB, relay.handlerFor(guidB));

    const Bytes payload = makeBytes(321);
    const auto filePath =
        optionsB.incomingDirectory / "nested" / "checksum.bin";
    std::filesystem::create_directories(filePath.parent_path());
    writeBytes(filePath, payload);

    bool called = false;
    sdk::Result callbackResult;
    FileTransferDigest digest{};
    bool hasSha256 = false;
    const auto started = a.requestChecksum(
        guidB, "nested/checksum.bin", true,
        [&](const sdk::Result& result, const FileTransferDigest& sha256,
            bool has, const std::string&) {
            called = true;
            callbackResult = result;
            digest = sha256;
            hasSha256 = has;
        },
        nullptr);
    assert(started.ok());
    pumpUntilIdle(relay, a, b, guidA);

    assert(called);
    assert(callbackResult.ok());
    assert(hasSha256);
    assert(digest == FileBlockCodec::checksum(payload,
                                              BlockChecksumMethod::Sha256));
}

void testUnicastOnlyConstraints() {
    FileTransferOptions options;
    options.selfGuid = "self";
    FileTransferService service(
        options, [](const std::string&, const Bytes&) -> sdk::Result {
            return {};
        });

    const char* invalidTargets[] = {"", "peer-a,peer-b", "peer-a;peer-b",
                                    "*", "all", "broadcast", "group:7"};
    for (const char* target : invalidTargets) {
        const auto push = service.pushFile(target, "missing.bin", "copy.bin",
                                           nullptr);
        assert(push.status == sdk::Status::InvalidArgument);
        const auto pull = service.pullFile(target, "remote.bin", "local.bin",
                                           nullptr);
        assert(pull.status == sdk::Status::InvalidArgument);
    }
}

void testMqttTopicAwareTransport() {
    LoopbackCloudTransport transport;
    assert(transport.connect().ok());

    std::string receivedTopic;
    Bytes received;
    assert(transport.subscribe(
        "sharepanel/mqtt", [&](const std::string& topic, const Bytes& payload) {
            receivedTopic = topic;
            received = payload;
        }));

    const std::string topic =
        "sharepanel/mqtt/groups/42/files/00112233445566778899aabbccddeeff/data";
    const Bytes payload{'a', 'b', 'c'};
    assert(transport.publishTo(topic, "envelope-1", payload).ok());
    assert(receivedTopic == topic);
    assert(received == payload);

    std::string wildcardTopic;
    assert(transport.subscribe(
        "sharepanel/mqtt/groups/42/files/#",
        [&](const std::string& topic, const Bytes&) { wildcardTopic = topic; }));
    assert(transport.publishTo(topic, "envelope-2", payload).ok());
    assert(wildcardTopic == topic);
}

void testMqttFileBroadcast() {
    TempDirGuard temp("sharepanel_mqtt_broadcast_tests");
    const Bytes source = makeBytes(1500);
    const auto sourcePath = temp.path() / "source.bin";
    writeBytes(sourcePath, source);

    std::vector<BroadcastFrame> frames;
    MqttFileBroadcastOptions senderOptions;
    senderOptions.selfGuid = "sender";
    senderOptions.groupId = 42;
    senderOptions.topicPrefix = "sharepanel/mqtt";
    senderOptions.chunkSize = 512;
    MqttFileBroadcast sender(
        senderOptions,
        [&](const std::string& topic, const Bytes& frame) -> sdk::Result {
            frames.push_back(BroadcastFrame{topic, frame});
            return {};
        });

    std::string distributionId;
    const auto started = sender.broadcastFile(
        sourcePath, "nested/broadcast.bin", &distributionId);
    assert(started.ok());
    assert(!distributionId.empty());
    assert(frames.size() >= 5);
    assert(sender.activeDistributionCount() == 0);
    assert(sender.stats().completed == 1);
    assert(frames.front().topic ==
           MqttFileBroadcast::controlTopic("sharepanel/mqtt", 42,
                                           distributionId));

    std::vector<FileTransferEvent> events;
    MqttFileBroadcastOptions receiverOptions = senderOptions;
    receiverOptions.selfGuid = "receiver";
    receiverOptions.incomingDirectory = temp.path() / "receiver-incoming";
    receiverOptions.groupState = []() {
        sdk::GroupAuthState state;
        state.authenticated = true;
        state.groupId = 42;
        state.guid = "receiver";
        return state;
    };
    receiverOptions.membershipChecker =
        [](std::uint32_t groupId, const std::string& senderGuid,
           std::string*) {
            return groupId == 42 && senderGuid == "sender";
        };
    MqttFileBroadcast receiver(
        receiverOptions,
        [&](const std::string&, const Bytes&) -> sdk::Result { return {}; });
    receiver.setEventHandler(
        [&](const FileTransferEvent& event) { events.push_back(event); });

    for (const auto& frame : frames) {
        std::string error;
        assert(receiver.handleFrame(frame.topic, frame.frame, &error));
        assert(error.empty());
    }
    const auto finalPath = temp.path() / "receiver-incoming" / "sender" /
                           distributionId / "nested" / "broadcast.bin";
    assert(std::filesystem::is_regular_file(finalPath));
    assert(readBytes(finalPath) == source);
    assert(receiver.activeDistributionCount() == 0);
    assert(receiver.stats().completed == 1);
    assert(std::any_of(events.begin(), events.end(),
                       [&](const FileTransferEvent& event) {
                           return event.type == EventType::Completed &&
                                  event.transferId == distributionId;
                       }));

    std::string foreignTopic = frames.front().topic;
    const std::string groupSegment = "/groups/42/";
    const auto pos = foreignTopic.find(groupSegment);
    assert(pos != std::string::npos);
    foreignTopic.replace(pos, groupSegment.size(), "/groups/43/");
    std::string foreignError;
    assert(receiver.handleFrame(foreignTopic, frames.front().frame,
                                &foreignError));
    assert(!foreignError.empty());
    assert(receiver.activeDistributionCount() == 0);

    FileTransferOptions unicastOptions;
    unicastOptions.selfGuid = "receiver";
    FileTransferService unicast(
        unicastOptions,
        [](const std::string&, const Bytes&) -> sdk::Result { return {}; });
    std::string unicastError;
    assert(unicast.handleFrame("sender", frames.front().frame,
                               &unicastError));
    assert(!unicastError.empty());
    assert(unicast.activeTransferCount() == 0);
}

} // namespace

void runFileTransferTests() {
    testFileBlockCodec();
    testFullFileProtocolCodec();
    testFileTransferCodec();
    testPushFlow();
    testPullFlow();
    testGroupServerDeliveredFrames();
    testRelayDoesNotStoreFiles();
    testChecksumRequest();
    testUnicastOnlyConstraints();
    testMqttTopicAwareTransport();
    testMqttFileBroadcast();
}

} // namespace tests
} // namespace sc
