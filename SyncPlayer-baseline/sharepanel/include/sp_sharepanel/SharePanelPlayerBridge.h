#pragma once

#include <QJsonObject>
#include <QString>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "SharePanel/Core/Types.h"
#include "SharePanel/SDK/GroupRecovery.h"
#include "control/PlayerCommandCodec.h"
#include "control/PlayerCommandModel.h"
#include "control/PlayerStatusModel.h"
#include "player/FileServerPullClient.h"
#include "player/PlaybackFrameSource.h"
#include "player/PlayerEndpoint.h"

class QTimer;

namespace sp_sharepanel {

struct SharePanelPlayerBridgeOptions {
    std::string centerHost = "127.0.0.1";
    std::uint16_t centerPort = 19600;
    std::string account;
    std::string password;
    std::string guid;
    std::string name;
    std::string mediaRoot;
    std::string preview = "video";
    int previewFps = 3;
    int previewWidth = 640;
    int previewHeight = 360;
    bool previewAllPlayers = true;
    bool fileTransferEnabled = true;
    int statusReportIntervalMs = 2000;
    int reconnectDelayMs = 1000;
};

// Connects the SyncPlayer host/replica GUI to the SharePanel AV management
// server (access server 19600 -> room member plane 19604), reusing the same
// PlayerCommandEvent / player.status.report / FrameRelay / fileserver-pull
// protocol as sharepanel-player.
class SharePanelPlayerBridge final : public spgs::player::PlayerEndpoint {
public:
    using PlaybackHandler = std::function<void(
        const spgs::player::PlayerPlaybackState&,
        const spgs::control::PlayerCommandEvent&)>;
    using StateHandler = std::function<void(bool ready, const std::string& error)>;
    using PositionProvider = std::function<std::int64_t()>;

    explicit SharePanelPlayerBridge(SharePanelPlayerBridgeOptions options);
    ~SharePanelPlayerBridge() override;

    void start();
    void stop();
    void setPlaybackHandler(PlaybackHandler handler);
    void setStateHandler(StateHandler handler);
    void setPositionProvider(PositionProvider provider);

    void setPlaybackPosition(std::int64_t positionUs, bool playing);
    spgs::player::PlayerPlaybackState playbackState() const { return state_; }
    const std::string& mediaRoot() const { return options_.mediaRoot; }
    QString resolveLocalMaterial(const QString& materialId,
                                 const QString& category) const;

    // PlayerEndpoint interface
    bool ready() const override;
    bool primary() const override;
    const std::string& guid() const override;
    std::uint32_t groupId() const override;
    bool sendPayload(const sc::Bytes& wire, std::string* error) override;

private:
    void onState(bool ready, const std::string& error);
    void onData(const sc::Bytes& wire);
    void handleStatusMessage(const QByteArray& json);
    void handleFileServerPull(const QByteArray& json);
    void sendFilePullProgress(const spgs::player::FilePullProgress& progress);
    void applyEvent(const spgs::control::PlayerCommandEvent& event);
    void sendAck(std::uint64_t seq, const std::string& cardId,
                 bool ok, const std::string& error);
    bool sendStatusReport(std::string* error = nullptr);

    SharePanelPlayerBridgeOptions options_;
    std::unique_ptr<sc::sdk::GroupRecoverySession> session_;
    std::unique_ptr<sc::filetransfer::FileTransferService> fileTransfer_;
    std::unique_ptr<spgs::player::FileServerPullClient> fileServerPull_;
    std::unique_ptr<spgs::player::PlaybackFrameSource> frameSource_;
    QTimer* statusTimer_ = nullptr;
    QTimer* frameTimer_ = nullptr;
    spgs::player::PlayerPlaybackState state_;
    std::uint32_t pullRoomId_ = 1;
    PlaybackHandler playbackHandler_;
    StateHandler stateHandler_;
    PositionProvider positionProvider_;
};

} // namespace sp_sharepanel
