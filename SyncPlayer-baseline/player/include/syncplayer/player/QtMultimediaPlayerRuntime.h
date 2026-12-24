#pragma once

#include <QImage>
#include <QObject>
#include <QRect>
#include <QString>
#include <QTimer>

#include <cstdint>

#include "syncplayer/fileserver/FileClient.h"
#include "syncplayer/fileserver/QtFileChannel.h"
#include "syncplayer/fileserver/QtJsonManifestStore.h"
#include "syncplayer/model/SyncState.h"
#include "syncplayer/player/QtMultimediaPlayerPort.h"
#include "syncplayer/sdk/FileMaterialStore.h"
#include "syncplayer/sdk/PlaybackController.h"
#include "syncplayer/sdk/QtTcpClientTransport.h"

class QWidget;

namespace syncplayer::player {

struct QtMultimediaPlayerRuntimeConfig {
    sdk::PlayerClientConfig client;
    std::string serverHost;
    std::uint16_t serverPort = 0;
    // 备用控制端口：主端口连接失败后自动切换，0 表示不启用。
    std::uint16_t serverBackupPort = 0;
    std::uint16_t filePort = 9600;
    // 服务端 HTTP/Web 预留端口：由服务发现下发。
    std::uint16_t serverHttpPort = 8080;
    sdk::FileMaterialStoreConfig material;
    sdk::PlaybackControllerConfig controller;
    QtMultimediaPlayerConfig player;
    int pumpIntervalMs = 10;
    protocol::MonoUs clockSyncIntervalUs = 5'000'000;
};

// Android/桌面 Qt Multimedia 运行时：主播和分播共用 FileClient 素材库。
class QtMultimediaPlayerRuntime final : public QObject,
                                       private fileserver::IFileClientListener,
                                       private fileserver::IFileChannelSink {
    Q_OBJECT

public:
    explicit QtMultimediaPlayerRuntime(QtMultimediaPlayerRuntimeConfig config,
                                       QObject* parent = nullptr);
    ~QtMultimediaPlayerRuntime() override;

    QtMultimediaPlayerRuntime(const QtMultimediaPlayerRuntime&) = delete;
    QtMultimediaPlayerRuntime& operator=(const QtMultimediaPlayerRuntime&) = delete;

    bool start();
    void stop();
    bool running() const noexcept { return running_; }
    void setAutoReconnect(bool on);
    bool autoReconnect() const noexcept { return autoReconnect_; }

    // 平板主播基础版：连上后按素材库顺序自动选片并循环播放（平板没有播放控制界面）。
    void setAutoHostLoop(bool on) noexcept { autoHostLoop_ = on; }
    // 平板主播手动控制：跳过当前项（上报播完，由服务端按列表循环换下一项）。
    void hostSkipCurrent() { finishAutoHostRound(); }

    bool sendHostMaterial(const QString& path, QString& error);
    bool cancelMaterialUpload();
    bool materialUploading() const noexcept { return materials_.materialUploading(); }
    bool refreshMaterials() { return materials_.refresh(); }
    bool deleteMaterial(const std::string& materialHash);
    bool selectMaterial(const std::string& materialHash);

    // 逐端音量（v5.1）：服务端远程设置本端音量/静音，变更后上报给服务端。
    bool setVolume(int percent);
    bool setMuted(bool muted);
    int volume() const noexcept { return volume_; }
    bool muted() const noexcept { return muted_; }

    sdk::PlaybackController& controller() noexcept { return controller_; }
    const sdk::PlaybackController& controller() const noexcept { return controller_; }
    sdk::PlayerClient& client() noexcept { return controller_.client(); }
    const sdk::PlayerClient& client() const noexcept { return controller_.client(); }
    fileserver::FileClient& materials() noexcept { return materials_; }
    const fileserver::FileClient& materials() const noexcept { return materials_; }
    sdk::PlayerPortStatus playerStatus() const { return player_.status(); }
    // 客户端状态聚合：source="client"，rooms 只填本端所在房间。
    model::SyncState snapshot() const;
    QWidget* videoWidget() const { return player_.videoWidget(); }
    void setVideoGeometry(const QRect& geometry)
    {
        player_.setVideoGeometry(geometry.x(), geometry.y(),
                                 geometry.width(), geometry.height());
    }
    const QtMultimediaPlayerRuntimeConfig& config() const noexcept { return config_; }
    const std::string& lastError() const noexcept { return lastError_; }

    protocol::Token token() const noexcept { return controller_.client().token(); }
    protocol::SessionId sessionId() const noexcept
    {
        return controller_.client().sessionId();
    }
    protocol::Epoch epoch() const noexcept { return controller_.client().epoch(); }
    protocol::ControlRev lastControlRev() const noexcept
    {
        return controller_.client().lastControlRev();
    }

signals:
    void clientStateChanged(int state);
    void playbackStateChanged(int state, qint64 positionUs, bool firstFrameReady,
                              bool audioAvailable, bool clockQualityOk);
    void runtimeError(const QString& message);
    // 本端音量/静音变化（本地滑杆或服务端下发都会触发），供 UI 回显。
    void portVolumeChanged(int volume, bool muted);
    void clockSynced(qint64 offsetUs, quint64 rttUs);
    void videoFrameReady(const QImage& image);
    void materialUploadState(const QString& text);
    void materialLibraryChanged();
    void materialLibraryStatus(const QString& text);

private:
    void updateHostSourcePaths();
    // 进房前置检查：本地清单文件是否全部存在（存在则直接进房）。
    bool localLibraryComplete();
    // 文件同步完成后才允许 Join；与房间无关的全局素材同步。
    void pumpMaterialStartupCheck();
    void onLibraryChanged() override;
    void onLibraryStatus(const std::string& message) override;
    void onUploadProgress(const std::string& materialHash, std::uint64_t offset,
                          std::uint64_t sizeBytes) override;
    void onMaterialOperationResult(const protocol::MaterialOperationResult& result) override;
    void onFileChannelMessage(const protocol::Message& message) override;
    void onFileChannelState(bool ready) override;

    void tick();
    void poll();
    void maybeClockSync();
    // 主播自动轮播：空闲时按素材库顺序选中下一个素材，交给服务端开新一轮。
    void maybeAutoHostAdvance();
    // 结束本轮并上报播完：端口在播时由控制层自动上报，否则直接发 PlaybackFinished。
    void finishAutoHostRound();
    void reportPortVolume(bool force);
    protocol::MonoUs localNow() const;
    protocol::MonoUs hostNow() const;

    QtMultimediaPlayerRuntimeConfig config_;
    QtMultimediaPlayerPort player_;
    fileserver::QtJsonManifestStore manifestStore_;
    fileserver::QtFileChannel fileChannel_;
    fileserver::FileClient materials_;
    sdk::QtTcpClientTransport transport_;
    sdk::PlaybackController controller_;
    QTimer pumpTimer_;
    QTimer reconnectTimer_;
    std::string uploadMaterialId_;

    bool running_ = false;
    bool autoReconnect_ = true;
    // 平板主播自动轮播（见 setAutoHostLoop）。
    bool autoHostLoop_ = false;
    protocol::MonoUs autoHostPlayAtUs_ = 0;
    // 自动轮播的播放周期：片尾上报 PlaybackFinished，服务端按列表循环换下一项。
    // playbackId 变化即视为新一轮，重置片尾检测与起播状态。
    protocol::PlaybackId autoHostRoundPlaybackId_ = 0;
    protocol::PositionUs autoHostLastPositionUs_ = 0;
    bool autoHostFinishSent_ = false;
    // 本轮首次尝试起播的时刻：长时间起不来说明轮次已过期，直接上报播完换下一项。
    protocol::MonoUs autoHostFirstPlayUs_ = 0;
    // 管理员踢出后只重连控制通道，不自动 Join/Resume 回房；文件下载不受影响。
    bool kickedWithoutRejoin_ = false;
    // 进房状态机：FileCheck=检查本地文件，FileSync=同步缺失文件，InRoom=可参与轮次。
    enum class StartupPhase { FileCheck, FileSync, InRoom };
    StartupPhase startupPhase_ = StartupPhase::FileCheck;
    bool materialCheckDone_ = false;
    protocol::MonoUs materialCheckRetryAtUs_ = 0;
    protocol::MonoUs materialCheckStatusAtUs_ = 0;
    protocol::MonoUs joinRetryAtUs_ = 0;
    bool fileChannelReady_ = false;
    // 下载信息展示：整体进度与速度采样。
    protocol::MonoUs progressSampleAtUs_ = 0;
    std::uint64_t progressSampleBytes_ = 0;
    double downloadBytesPerSec_ = 0.0;
    sdk::ClientState lastClientState_ = sdk::ClientState::Idle;
    sdk::PlayerPortState lastPlayerState_ = sdk::PlayerPortState::Idle;
    bool lastFirstFrameReady_ = false;
    bool lastAudioAvailable_ = false;
    bool lastClockQualityOk_ = false;
    std::string lastError_;
    protocol::MonoUs lastClockSyncUs_ = 0;
    // 回退开关：SYNC_LEGACY_CLOCK_DOMAIN=1 时保持旧时钟域行为。
    bool legacyClockDomain_ = false;
    bool clockEmitted_ = false;
    std::int64_t lastClockOffsetUs_ = 0;
    std::uint64_t lastClockRttUs_ = 0;
    int volume_ = 100;
    bool muted_ = false;
    bool portVolumeReported_ = false;
    std::uint8_t lastPortVolume_ = 0;
    bool lastPortMuted_ = false;
    // 服务端下发的灯光库明细缓存（v5.2，只读）；未收到时为空。
    protocol::LightingLibrary lightingLibrary_;
    bool lightingLibrarySet_ = false;
};

} // namespace syncplayer::player
