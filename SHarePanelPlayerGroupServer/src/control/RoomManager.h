#pragma once

#include <QByteArray>
#include <QCoreApplication>
#include <QHash>
#include <QJsonArray>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QString>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "SharePanel/GroupServerBase/GroupServerUnit.h"
#include "SharePanel/SDK/SharePanelServerSdk.h"
#include "config/RoomManagerConfig.h"
#include "control/CommandArbiter.h"
#include "control/FrameRelay.h"
#include "control/LocalReplicaSupervisor.h"
#include "control/PlayerStatusMonitor.h"
#include "control/RoomFileBridge.h"
#include "syncplayer/lighting/LightingAssetStore.h"
#include "syncplayer/lighting/LightingBindingStore.h"
#include "syncplayer/room/RoomPlaybackService.h"
#include "syncplayer/session/SessionService.h"
#include "syncplayer/storage/IRoomStateStore.h"

class QCommandLineParser;
class QTcpServer;
class QTcpSocket;
class QTimer;

namespace spgs::control {

// One isolated room / group manager inside sharepanel-player-group-server.
// Owns its embedded SharePanel group server uplink, room state machine,
// command arbiter, ack collector and playback management control port.
class RoomManager final : public sc::groupserver::GroupServerUnit {
public:
    static constexpr sc::groupserver::GroupServerIdentity kIdentity =
        sc::groupserver::GroupServerIdentity::AvManagement;

    struct StartOptions {
        QCoreApplication* app = nullptr;
        const QCommandLineParser* parser = nullptr; // null => room config only
        std::string dataRoot;
        std::string mediaBaseDir = "media";
        std::string lightingDir;
        std::string roomConfigPath;
        syncplayer::lighting::LightingAssetStore* assets = nullptr;
        syncplayer::lighting::LightingBindingStore* bindings = nullptr;
    };

    explicit RoomManager(spgs::config::RoomConfig config);
    ~RoomManager();

    RoomManager(const RoomManager&) = delete;
    RoomManager& operator=(const RoomManager&) = delete;

    // Returns an empty string on success, or a human-readable error.
    std::string start(const StartOptions& options);
    void setStatusError(const QString& error) { setError(error); }

    std::uint32_t roomId() const noexcept { return config_.roomId; }
    quint16 clientPort() const noexcept { return clientPort_; }
    quint16 controlPort() const noexcept { return controlPort_; }
    bool uplinkEnabled() const noexcept { return uplinkEnabled_; }
    const std::string& deviceAddress() const noexcept { return deviceAddress_; }
    int expectedUnitId() const noexcept { return expectedUnitId_; }
    std::uint32_t groupIdBase() const noexcept { return groupIdBase_; }
    std::uint32_t maxReplicasPerRoom() const noexcept { return maxReplicasPerRoom_; }
    const QJsonObject& config() const noexcept { return config_.values; }
    syncplayer::room::RoomPlaybackService& rooms() noexcept { return *rooms_; }
    syncplayer::session::SessionService& sessions() noexcept { return *sessions_; }
    FrameRelay& frameRelay() noexcept { return *frameRelay_; }
    PlayerStatusView statusView() const;
    const QString& mediaRoot() const noexcept { return mediaRoot_; }
    const std::string& selfFileGuid() const noexcept { return selfFileGuid_; }

    struct DispatchProgressEntry {
        QString batchId;
        QString guid;
        QString category;
        QString path;
        QString state; // "pending" | "running" | "done" | "failed"
        double ratio = 0.0;
        QString error;
        qint64 updatedAtMs = 0;
    };
    void updateDispatchProgress(const QString& key,
                                const DispatchProgressEntry& entry);
    QJsonArray dispatchProgressJson(const QString& batchId = QString()) const;

    // Handle a line from the playback management control port; returns the
    // group-level ack JSON (without trailing newline).
    QByteArray handleControlLine(const QByteArray& input,
                                 QTcpSocket* requester = nullptr);

    // Handle a BusinessPayload(Json) observed on the member or uplink plane.
    void handleBusinessPayload(std::uint64_t clientId, const sc::Bytes& payload);

    // Send a planned-offline notice and close the embedded group server.
    void notifyOffline(const std::function<void(bool, const std::string&)>& callback);
    void close();

private:
    QJsonObject statusExtras() const override;

    spgs::control::GroupCommandAck handleCommand(const QByteArray& input,
                                                 QTcpSocket* requester = nullptr);
    QByteArray handleFileCommand(const QByteArray& input);
    void handleFilePullProgress(const QByteArray& json, std::uint64_t clientId);
    void handleAck(const sc::Bytes& payload);
    void emitGroupAck(const spgs::control::GroupCommandAck& ack);
    void handleStatusEvent(const spgs::control::PlayerStatusEvent& event);
    void onStatusTick();
    void emitControlLine(const QByteArray& json);

    spgs::config::RoomConfig config_;
    std::unique_ptr<syncplayer::storage::IRoomStateStore> stateStore_;
    std::unique_ptr<syncplayer::room::RoomPlaybackService> rooms_;
    std::unique_ptr<syncplayer::session::SessionService> sessions_;

    sc::sdk::IntermediateServerHandle groupServer_;
    std::unique_ptr<spgs::control::CommandArbiter> arbiter_;
    spgs::control::CommandAckCollector ackCollector_;
    std::unique_ptr<spgs::control::PlayerStatusMonitor> statusMonitor_;
    std::unique_ptr<RoomFileBridge> fileTransfer_;
    std::unique_ptr<FrameRelay> frameRelay_;
    std::unique_ptr<LocalReplicaSupervisor> localReplica_;
    QString mediaRoot_;
    std::string selfFileGuid_;
    mutable QMutex dispatchProgressMutex_;
    QHash<QString, DispatchProgressEntry> dispatchProgress_;

    quint16 clientPort_ = 0;
    quint16 controlPort_ = 0;
    bool uplinkEnabled_ = false;
    std::uint32_t expectedPlayersOverride_ = 0;
    std::uint32_t groupIdBase_ = 1000;
    std::uint32_t maxReplicasPerRoom_ = 2;
    int expectedUnitId_ = 0;
    std::string deviceAddress_;
    std::uint64_t codecSeq_ = 900000;

    QTcpServer* controlServer_ = nullptr;
    QTimer* statusTimer_ = nullptr;
    QList<QTcpSocket*> controlSockets_;
    QHash<QTcpSocket*, QByteArray> lineBuffers_;
    QHash<qint64, QTcpSocket*> ackSockets_;
};

} // namespace spgs::control
