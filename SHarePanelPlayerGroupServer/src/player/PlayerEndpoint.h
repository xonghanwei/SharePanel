#pragma once

#include <QJsonObject>
#include <QString>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "SharePanel/Codec/AvEventCodec.h"
#include "SharePanel/File/FileTransferService.h"
#include "SharePanel/SDK/GroupRecovery.h"
#include "control/PlayerCommandCodec.h"
#include "control/PlayerStatusModel.h"
#include "player/FileServerPullClient.h"

class QTimer;

namespace spgs::player {

// Connection options for one player endpoint (primary or replica). The role is
// not configured locally: the group server reports `primary` in
// group.join.resp, so the database remains the single source of truth.
struct PlayerEndpointOptions {
    std::string centerHost = "127.0.0.1";
    std::uint16_t centerPort = 19020;
    std::string account;
    std::string password;
    std::string guid;
    std::string name;
    int connectTimeoutMs = 3000;
    int authTimeoutMs = 3000;
    int reconnectDelayMs = 1000;
    int heartbeatIntervalMs = 3000;
    int heartbeatTimeoutMs = 2000;
    int expectedUnitId = -1;          // -1 derives from groupId, 0 accepts any
    std::uint32_t groupIdBase = 1000; // groupId -> device address base
    int statusReportIntervalMs = 2000; // 0 disables periodic status reports
    bool reportUnreachable = true;
    std::string mediaRoot;              // player-local media directory
    bool fileTransferEnabled = true;
};

struct PlayerPlaybackState {
    std::uint32_t groupId = 0;
    std::string primaryGuid;
    std::uint64_t epoch = 0;
    std::uint64_t playbackId = 0;
    std::uint64_t controlRev = 0;
    std::uint64_t hostSeq = 0;
    std::int64_t startAtHostMonoUs = 0;
    std::int64_t localStartAtMonoUs = 0; // locally calibrated playback start (steady clock)
    std::string cardId;
    std::string action;
    QJsonObject params;
    int avUnitId = 0;
    int avEvent = 0;
    int avValue = 0;
    int avAction = 0;
    std::string avApiName;
    bool prepared = false;
    bool playing = false;
    std::uint64_t appliedEvents = 0;
    std::uint64_t rejectedEvents = 0;
    std::string lastError;
    bool waitingNewPrimary = false;
    std::string primaryOfflineReason;
};

// Player-side endpoint built on SharePanelClientSdk's GroupRecoverySession.
// It carries BusinessPayload(Json) PlayerCommandEvent / PlayerCommandAck on
// the group member plane, keeping the one-primary + N-replicas sync semantics
// arbitrated by the player group server.
class PlayerEndpoint final {
public:
    using EventHandler = std::function<void(
        const PlayerPlaybackState&, const spgs::control::PlayerCommandEvent&)>;
    using StateHandler = std::function<void(bool ready, const std::string& error)>;
    using PrimaryStateHandler = std::function<void(
        bool waitingNewPrimary, const std::string& reason,
        const std::string& primaryGuid)>;

    explicit PlayerEndpoint(PlayerEndpointOptions options);
    ~PlayerEndpoint();

    void start();
    void stop();

    bool ready() const;
    bool primary() const;
    const std::string& guid() const noexcept { return options_.guid; }
    bool waitingNewPrimary() const { return state_.waitingNewPrimary; }
    std::uint32_t groupId() const;
    sc::sdk::DispatchInfo dispatchInfo() const;
    sc::sdk::GroupConnectionStatus connectionStatus() const;
    const PlayerPlaybackState& playbackState() const { return state_; }

    void setEventHandler(EventHandler handler);
    void setStateHandler(StateHandler handler);
    void setPrimaryStateHandler(PrimaryStateHandler handler);

    // Sends a PlayerCommand request wrapped in BusinessPayload(Json).
    bool sendCommand(const spgs::control::PlayerCommand& command,
                     std::string* error = nullptr);
    bool sendPayload(const sc::Bytes& wire, std::string* error = nullptr);
    bool sendStatusReport(std::string* error = nullptr);
    sc::filetransfer::FileTransferService* fileTransfer() const {
        return fileTransfer_.get();
    }

private:
    void onData(const sc::Bytes& wire);
    void onState(bool ready, const std::string& error);
    void applyEvent(const spgs::control::PlayerCommandEvent& event);
    void applyAvEvent(const sc::codec::AvCodecDecodedEvent& decoded);
    void handleStatusMessage(const QByteArray& json);
    void handleFileServerPull(const QByteArray& json);
    void sendFilePullProgress(const FilePullProgress& progress);
    void notifyPrimaryState(const std::string& reason = {});
    void sendAck(std::uint64_t seq,
                 const std::string& cardId,
                 bool ok,
                 const std::string& error);

    PlayerEndpointOptions options_;
    sc::sdk::GroupRecoveryOptions recoveryOptions_;
    std::unique_ptr<sc::sdk::GroupRecoverySession> session_;
    std::unique_ptr<sc::filetransfer::FileTransferService> fileTransfer_;
    std::unique_ptr<FileServerPullClient> fileServerPull_;
    std::uint32_t pullRoomId_ = 0;
    PlayerPlaybackState state_;
    std::uint64_t directSeq_ = 100000;
    EventHandler eventHandler_;
    StateHandler stateHandler_;
    PrimaryStateHandler primaryStateHandler_;
    QTimer* statusTimer_ = nullptr;
};

} // namespace spgs::player
