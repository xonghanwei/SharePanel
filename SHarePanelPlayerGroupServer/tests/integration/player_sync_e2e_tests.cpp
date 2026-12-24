// 步骤 3 集成测试：独立 Qt6 播放器数据面 + 同步核心闭环。
// 真实 TCP 客户端验证 Join → Prepare → AllReady → Scheduled → Timecode。
#include <QByteArray>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHostAddress>
#include <QTcpSocket>

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/room/RoomPlaybackService.h"
#include "syncplayer/session/SessionService.h"
#include "syncplayer/storage/MemoryRoomStateStore.h"
#include "syncplayer/transport/MonoClock.h"
#include "transport/PlayerTcpServer.h"

using namespace syncplayer;
using namespace syncplayer::protocol;
using namespace syncplayer::room;
using namespace syncplayer::session;
using namespace syncplayer::storage;
using namespace syncplayer::transport;

namespace {

const std::string kHash(64, 'b');
int g_failures = 0;

void expect(bool condition, const char* expression, int line)
{
    if (condition) {
        return;
    }
    std::printf("  FAIL line %d: %s\n", line, expression);
    ++g_failures;
}

#define EXPECT(expr) expect((expr), #expr, __LINE__)

class PlayerClient {
public:
    PlayerClient(quint16 port, RoomId roomId)
        : roomId_(roomId)
    {
        QObject::connect(&socket_, &QTcpSocket::readyRead, [this] { readAvailable(); });
        socket_.connectToHost(QHostAddress::LocalHost, port);
    }

    ~PlayerClient() { socket_.abort(); }

    bool waitConnected(int timeoutMs = 3000)
    {
        return waitUntil(
            [this] { return socket_.state() == QAbstractSocket::ConnectedState; },
            timeoutMs);
    }

    bool sendMessage(const Message& message)
    {
        std::vector<std::uint8_t> bytes;
        if (!encodeMessage(message, bytes).ok()) {
            return false;
        }
        socket_.write(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<qint64>(bytes.size()));
        socket_.flush();
        return true;
    }

    template <typename T>
    std::optional<T> nextMessage(int timeoutMs = 3000)
    {
        const bool available = waitUntil(
            [this] {
                for (std::size_t index = cursor_; index < messages_.size(); ++index) {
                    if (std::holds_alternative<T>(messages_[index])) {
                        return true;
                    }
                }
                return false;
            },
            timeoutMs);
        if (!available) {
            return std::nullopt;
        }
        for (std::size_t index = cursor_; index < messages_.size(); ++index) {
            if (std::holds_alternative<T>(messages_[index])) {
                T value = std::get<T>(messages_[index]);
                cursor_ = index + 1;
                return value;
            }
        }
        return std::nullopt;
    }

    RoomId roomId() const { return roomId_; }

private:
    bool waitUntil(const std::function<bool()>& predicate, int timeoutMs)
    {
        QElapsedTimer timer;
        timer.start();
        while (!predicate()) {
            if (timer.elapsed() > timeoutMs) {
                return false;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        }
        return true;
    }

    void readAvailable()
    {
        const QByteArray data = socket_.readAll();
        decoder_.append(reinterpret_cast<const std::uint8_t*>(data.constData()),
                        static_cast<std::size_t>(data.size()));
        for (;;) {
            FrameDecodeResult decoded = decoder_.nextFrame();
            if (decoded.status.needMoreData() || !decoded.status.ok()) {
                break;
            }
            MessageDecodeResult message = decodeFramePayload(
                decoded.frame.header, ByteView(decoded.frame.payload));
            if (message.message.has_value()) {
                messages_.push_back(std::move(*message.message));
            }
        }
    }

    QTcpSocket socket_;
    FrameDecoder decoder_;
    std::vector<Message> messages_;
    std::size_t cursor_ = 0;
    RoomId roomId_ = 0;
};

struct Joined {
    JoinResultCode result = JoinResultCode::Rejected;
    SessionId sessionId = 0;
    Token token = 0;
};

Joined joinClient(PlayerClient& client, Role role, const std::string& mac)
{
    JoinRequest request;
    request.roomId = client.roomId();
    request.role = role;
    request.sessionId = kUnassignedSessionId;
    request.mac = mac;
    request.name = mac;
    Joined joined;
    if (!client.sendMessage(request)) {
        return joined;
    }
    const auto reply = client.nextMessage<JoinReply>();
    if (!reply.has_value()) {
        return joined;
    }
    joined.result = reply->result;
    joined.sessionId = reply->sessionId;
    joined.token = reply->token;
    if (reply->result == JoinResultCode::Ok) {
        (void)client.nextMessage<RoomSnapshot>();
    }
    return joined;
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);

    MemoryRoomStateStore store;
    RoomPlaybackService rooms(store);
    SessionServiceConfig config;
    SessionService sessions(rooms, config);
    rooms.attachSessions(sessions);

    spgs::transport::PlayerTcpServer server(sessions);
    server.setAutoTickInterval(20);
    if (!server.listen(QHostAddress::LocalHost, 0)) {
        std::printf("FAIL listen\n");
        return 1;
    }
    const quint16 port = server.port();
    constexpr RoomId kRoomId = 9101;

    PlayerClient host(port, kRoomId);
    PlayerClient replica1(port, kRoomId);
    PlayerClient replica2(port, kRoomId);
    EXPECT(host.waitConnected());
    EXPECT(replica1.waitConnected());
    EXPECT(replica2.waitConnected());

    const Joined hostJoin = joinClient(host, Role::Host, "e2e-host");
    const Joined r1Join = joinClient(replica1, Role::Replica, "e2e-r1");
    const Joined r2Join = joinClient(replica2, Role::Replica, "e2e-r2");
    EXPECT(hostJoin.result == JoinResultCode::Ok);
    EXPECT(r1Join.result == JoinResultCode::Ok);
    EXPECT(r2Join.result == JoinResultCode::Ok);

    const Epoch epoch = rooms.epoch(kRoomId);
    Prepare prepare;
    prepare.epoch = epoch;
    prepare.playbackId = 1;
    prepare.materialId = "e2e-material";
    prepare.materialHash = kHash;
    prepare.playlistRevision = 1;
    prepare.startPositionUs = 0;
    prepare.expectedMask = 0;
    prepare.syncStrictness = 0; // Follow 自动起播
    EXPECT(rooms.prepare(kRoomId, prepare).ok());
    (void)server.tick(0);

    EXPECT(host.nextMessage<Prepare>().has_value());
    EXPECT(replica1.nextMessage<Prepare>().has_value());
    EXPECT(replica2.nextMessage<Prepare>().has_value());

    const auto makeReady = [&](const Joined& joined, Role role) {
        Ready ready;
        ready.auth = AuthBlock{kRoomId, role, joined.sessionId, joined.token};
        ready.epoch = epoch;
        ready.playbackId = 1;
        ready.materialHash = kHash;
        ready.ready = true;
        return ready;
    };
    EXPECT(replica1.sendMessage(makeReady(r1Join, Role::Replica)));
    EXPECT(replica2.sendMessage(makeReady(r2Join, Role::Replica)));
    EXPECT(replica1.nextMessage<AllReady>().has_value());
    EXPECT(replica2.nextMessage<AllReady>().has_value());
    EXPECT(host.nextMessage<AllReady>().has_value());

    EXPECT(host.sendMessage(makeReady(hostJoin, Role::Host)));
    const auto hostScheduled = host.nextMessage<Scheduled>(2000);
    const auto r1Scheduled = replica1.nextMessage<Scheduled>(2000);
    const auto r2Scheduled = replica2.nextMessage<Scheduled>(2000);
    EXPECT(hostScheduled.has_value());
    EXPECT(r1Scheduled.has_value());
    EXPECT(r2Scheduled.has_value());
    EXPECT(hostScheduled.has_value() && hostScheduled->playbackId == 1);
    EXPECT(r1Scheduled.has_value() && r2Scheduled.has_value() &&
           r1Scheduled->startAtHostMonoUs == r2Scheduled->startAtHostMonoUs);

    Timecode timecode;
    timecode.epoch = epoch;
    timecode.playbackId = 1;
    timecode.positionUs = 1'234'567;
    (void)sessions.broadcastTimecode(kRoomId, timecode);
    (void)server.tick(0);
    const auto r1Timecode = replica1.nextMessage<Timecode>();
    const auto r2Timecode = replica2.nextMessage<Timecode>();
    EXPECT(r1Timecode.has_value() && r1Timecode->positionUs == 1'234'567);
    EXPECT(r2Timecode.has_value() && r2Timecode->positionUs == 1'234'567);

    server.close();
    if (g_failures == 0) {
        std::printf("[PASS] player_sync_e2e_tests (Join/Prepare/AllReady/Scheduled/Timecode)\n");
        return 0;
    }
    std::printf("[FAIL] player_sync_e2e_tests: %d assertions failed\n", g_failures);
    return 1;
}
