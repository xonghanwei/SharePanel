#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QHostAddress>
#include <QTemporaryDir>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "control/FrameRelay.h"
#include "control/MonitorWeb.h"
#include "control/PlayerFrameModel.h"
#include "control/RoomMediaLayout.h"

using namespace spgs::control;

namespace {

int g_failures = 0;

void expect(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++g_failures;
    }
}

void testRoomMediaLayout()
{
    QTemporaryDir temp;
    expect(temp.isValid(), "temporary dir created");
    const auto layout = ensureRoomMediaLayout(temp.path(), 2, 1003);
    expect(layout.ok(), "room media layout created");
    expect(layout.root == QDir(temp.path()).filePath("media/room-2-1003"),
           "room folder name is room-<roomId>-<groupId>");
    expect(QFileInfo::exists(layout.audioDir + "/.") &&
               QFileInfo::exists(layout.videoDir + "/.") &&
               QFileInfo::exists(layout.lightingDir + "/.") &&
               QFileInfo::exists(layout.incomingDir + "/."),
           "audio/video/lighting/incoming folders exist");

    expect(normalizeMediaCategory(QStringLiteral("音频")) == QStringLiteral("音频"),
           "chinese audio category");
    expect(normalizeMediaCategory(QStringLiteral("video")) == QStringLiteral("视频"),
           "video alias");
    expect(normalizeMediaCategory(QStringLiteral("LIGHT")) == QStringLiteral("灯光"),
           "light alias");
    expect(normalizeMediaCategory(QStringLiteral("other")).isEmpty(),
           "invalid category rejected");

    std::string error;
    expect(validateMediaRelativePath(QStringLiteral("视频"),
                                     QStringLiteral("sub/demo.mp4"), &error),
           "normal relative path accepted");
    expect(!validateMediaRelativePath(QStringLiteral("视频"),
                                      QStringLiteral("../音频/secret.mp4")),
           "path traversal rejected");
    expect(!validateMediaRelativePath(QStringLiteral("视频"),
                                      QStringLiteral("/etc/passwd")),
           "absolute path rejected");
    expect(!validateMediaRelativePath(QStringLiteral("视频"),
                                      QStringLiteral("C:/Windows/win.ini")),
           "drive path rejected");

    const QString resolved = resolveMediaPath(
        layout.root, QStringLiteral("视频"), QStringLiteral("sub/demo.mp4"));
    expect(resolved.startsWith(layout.videoDir + QStringLiteral("/")),
           "resolved path stays under category folder");
    expect(resolveMediaPath(layout.root, QStringLiteral("视频"),
                            QStringLiteral("../音频/x.mp4")).isEmpty(),
           "escape path resolves to empty");
}

void testFrameCodecAndRelay()
{
    QByteArray jpeg("FAKE-JPEG-PAYLOAD-FOR-RELAY-TEST-0123456789");
    QByteArray sha = QCryptographicHash::hash(jpeg, QCryptographicHash::Sha256).toHex();
    const std::uint32_t chunkSize = 16;
    const std::uint32_t totalChunks =
        static_cast<std::uint32_t>((jpeg.size() + chunkSize - 1) / chunkSize);

    PlayerFrameOffer offer;
    offer.guid = "guid-primary-player";
    offer.groupId = 1002;
    offer.roomId = 1;
    offer.frameId = "guid-primary-player-1";
    offer.width = 640;
    offer.height = 360;
    offer.size = static_cast<std::uint64_t>(jpeg.size());
    offer.totalChunks = totalChunks;
    offer.sha256 = sha.toStdString();
    offer.primary = true;
    offer.timestampUs = 123456;

    const QByteArray offerJson = encodeFrameOffer(offer);
    PlayerFrameOffer decodedOffer;
    expect(decodeFrameOffer(offerJson, &decodedOffer), "offer roundtrip");
    expect(decodedOffer.guid == offer.guid && decodedOffer.frameId == offer.frameId,
           "offer identity preserved");

    FrameRelay relay;
    std::string error;
    expect(relay.handlePayload(offerJson, &error), "relay accepts offer");
    for (std::uint32_t index = 0; index < totalChunks; ++index) {
        PlayerFrameChunk chunk;
        chunk.guid = offer.guid;
        chunk.frameId = offer.frameId;
        chunk.index = index;
        chunk.total = totalChunks;
        chunk.data = jpeg.mid(static_cast<int>(index * chunkSize),
                              static_cast<int>(chunkSize));
        const QByteArray chunkJson = encodeFrameChunk(chunk);
        PlayerFrameChunk decodedChunk;
        expect(decodeFrameChunk(chunkJson, &decodedChunk), "chunk roundtrip");
        expect(relay.handlePayload(chunkJson, &error), "relay accepts chunk");
    }
    expect(relay.latestFrame(offer.guid) == jpeg, "relay reconstructed JPEG");
    expect(relay.activeAssemblies() == 0, "assembly cleared on completion");
    expect(relay.latestFrames().size() == 1, "one latest frame per player");
    const QByteArray meta = relay.toJson();
    expect(meta.contains("guid-primary-player") && meta.contains(sha),
           "frame metadata includes guid and sha256");
}

void testMonitorPeerAllowlist()
{
    expect(isAllowedMonitorPeer(QHostAddress(QStringLiteral("127.0.0.1"))),
           "loopback peer allowed");
    expect(isAllowedMonitorPeer(QHostAddress(QStringLiteral("192.168.1.23"))),
           "192.168 LAN peer allowed");
    expect(isAllowedMonitorPeer(QHostAddress(QStringLiteral("10.0.0.7"))),
           "10.x LAN peer allowed");
    expect(isAllowedMonitorPeer(QHostAddress(QStringLiteral("172.16.5.9"))),
           "172.16 LAN peer allowed");
    expect(isAllowedMonitorPeer(
               QHostAddress(QStringLiteral("::ffff:192.168.1.23"))),
           "IPv4-mapped IPv6 LAN peer allowed");
    expect(!isAllowedMonitorPeer(QHostAddress(QStringLiteral("8.8.8.8"))),
           "public IPv4 peer rejected");
    expect(!isAllowedMonitorPeer(
               QHostAddress(QStringLiteral("::ffff:8.8.8.8"))),
           "IPv4-mapped IPv6 public peer rejected");
    expect(!isAllowedMonitorPeer(
               QHostAddress(QStringLiteral("2001:4860:4860::8888"))),
           "public IPv6 peer rejected");
}

} // namespace

int main()
{
    testRoomMediaLayout();
    testFrameCodecAndRelay();
    testMonitorPeerAllowlist();
    if (g_failures != 0) {
        std::fprintf(stderr, "av_management_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("av_management_tests: PASS\n");
    return 0;
}
