#pragma once

#include <QImage>
#include <QObject>
#include <QString>
#include <QTimer>

#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

#include "syncplayer/fileserver/FileClient.h"
#include "syncplayer/player/LocalMaterialLibrary.h"
#include "syncplayer/player/SuperPlayerAdapter.h"
#include "syncplayer/player/SuperPlayerEngine.h"
#include "syncplayer/player/timecode/TimecodeOutput.h"
#include "syncplayer/sdk/FileMaterialStore.h"
#include "syncplayer/sdk/LightingPluginApi.h"
#include "syncplayer/sdk/PlaybackController.h"
#include "syncplayer/sdk/QtTcpClientTransport.h"

class QLibrary;

namespace syncplayer::player {

// 时间码外发：主播/分播各自独立配置。outputs 可多选（udp,midi,slot），
// 空列表时按旧配置 enabled 兼容为 udp。midiDevice 为端口号：-1=系统默认，
// 其它值=设备枚举下标（Windows WinMM / Linux ALSA rawmidi 语义一致）。
struct TimecodeConfig {
    bool enabled = false;
    std::string ip;
    std::uint16_t port = 0;
    std::vector<std::string> outputs;
    int midiDevice = -1;
};

struct PlayerLightingConfig {
    std::string sourceDirectory;
    std::string cacheDirectory;
};

// 输出目标与 sdk::LightingOutputConfig 字段一一对应，避免引擎层依赖灯光实现头。
struct PlayerLightingOutputConfig {
    struct Target {
        std::string host;
        std::uint16_t port = 6454;
    };
    std::vector<Target> targets;
    std::uint16_t defaultPort = 6454;
    std::string dmxPortName;
    int dmxBaudRate = 0;
    int dmxUniverse = -1;
    bool blackoutOnStop = true;
};

struct PlayerRuntimeConfig {
    sdk::PlayerClientConfig client;
    std::string serverHost;
    std::uint16_t serverPort = 0;
    // 备用控制端口：主端口堵塞或连接超时后自动切换，0 表示不启用。
    std::uint16_t serverBackupPort = 0;
    std::uint16_t filePort = 9900;
    // 服务端 HTTP/Web 预留端口：由服务发现下发，供后续远程监控/网页入口使用。
    std::uint16_t serverHttpPort = 8080;
    sdk::FileMaterialStoreConfig material;
    // 灯光：仅在确认 Follow（Prepare.syncStrictness==0）后才按此配置惰性构造端口。
    PlayerLightingConfig lighting;
    PlayerLightingOutputConfig lightingOutput;
    bool enableLighting = false;
    // 快照上报兜底周期（微秒）：无 I 帧时按 10Hz 兜底。
    protocol::MonoUs snapshotIntervalUs = 100'000;
    // 关键帧触发：播放中到 I 帧立即上报全量状态；关闭后退回固定兜底周期。
    bool snapshotKeyframeTrigger = true;
    sdk::PlaybackControllerConfig controller;
    SuperPlayerAdapterConfig adapter;
    TimecodeConfig timecode;
    int pumpIntervalMs = 10;
    protocol::MonoUs clockSyncIntervalUs = 5'000'000;
    // 播放过程中的手动切素材：三层管控。
    // 1) 自动播放模式下恒禁止（本项无法放开）；
    // 2) 非自动播放时，此项为 false 也禁止手动；
    // 3) 允许时走手动停止流程（视同主播主动结束本轮）。
    bool manualSwitchEnabled = true;
    // 分播控制开关预留：默认关闭。开启意在让该节点取得主播身份（接管），当前版本不生效。
    bool replicaControlEnabled = false;
    // Sync-Lock 主播端定位开关：默认关闭；仅当本端为主播且会话为 Sync-Lock 时生效。
    bool seekEnabled = false;
    // Sync-Lock 主播端变速开关：默认关闭；仅当本端为主播且会话为 Sync-Lock 时生效。
    bool rateEnabled = false;
};

// 桌面播放器运行时：主播和分播共用 FileClient 同步、缓存并获取素材。
class PlayerRuntime final : public QObject,
                            private fileserver::IFileClientListener {
    Q_OBJECT

public:
    explicit PlayerRuntime(PlayerRuntimeConfig config, QObject* parent = nullptr);
    ~PlayerRuntime() override;

    PlayerRuntime(const PlayerRuntime&) = delete;
    PlayerRuntime& operator=(const PlayerRuntime&) = delete;

    bool start();
    void stop();
    bool running() const noexcept { return running_; }

    // 上传只加入服务器素材库；播放由 selectMaterial() 显式触发。
    bool sendHostMaterial(const QString& path, QString& error);
    // 批量上传文件或文件夹；目录递归收集媒体文件，哈希并发、上传串行。
    bool sendHostMaterials(const QStringList& paths, QString& error);
    // 把素材复制进本地素材目录，复制完成后立即执行一次同步。
    // 复制在工作线程执行（4K 素材往往上 GB，同步复制会把界面卡住数秒），
    // 立即返回 true 表示已开始导入，结果通过 materialImportFinished 通知。
    bool copyMaterialsToLocalFolder(const QStringList& inputs, QString& error);
    // U 盘导入：复制素材到本地目录后立即执行一次同步。
    bool importUsbMaterials(const QStringList& paths, QString& error);
    bool cancelMaterialUpload();
    bool materialUploading() const noexcept
    {
        return !uploadInFlight_.empty() || !uploadReady_.empty() ||
            uploadHashOutstanding_ > 0 || !uploadPlanned_.empty() || planPending_;
    }
    bool refreshMaterials() { return materials_.refresh(); }
    bool deleteMaterial(const std::string& materialHash);
    bool selectMaterial(const std::string& materialHash);

    // 播放中手动切素材的判定结果。
    enum class ManualSwitchDecision {
        Allowed,
        DeniedAutoPlay,
        DeniedByConfig,
    };
    // 无进行中轮次或允许手动时返回 Allowed；自动播放优先于配置判定。
    ManualSwitchDecision manualSwitchDecision() const noexcept;
    // 播放中手动切素材：被禁返回 false 并写入原因；允许时强制结束当前素材
    // （等同主播主动结束本轮），待回执收齐回到 Idle 后再加载目标素材。
    bool requestManualSwitch(const std::string& materialHash, QString& reason);

    // 播放列表：顺序即服务器素材库顺序，各端一致。主播启动自动选中首项并预热。
    bool selectFirstPlaylistItem();
    // 用户显式停止：抑制「播完自动下一项」。
    bool stopPlayback();
    // 0=顺序播放，1=列表循环（默认），2=单曲循环。
    void setLoopMode(int mode);
    int loopMode() const noexcept { return loopMode_; }
    // Sync-Lock 主播端定位/变速开关（是否真正可用还取决于角色与会话模式）。
    void setSeekEnabled(bool on);
    bool seekEnabled() const noexcept { return config_.seekEnabled; }
    void setRateEnabled(bool on);
    bool rateEnabled() const noexcept { return config_.rateEnabled; }
    // 自动播放：勾选后按播放列表顺序自动起播，支持中途取消与异常素材跳过。
    void setAutoPlay(bool on);
    bool autoPlay() const noexcept { return autoPlay_; }
    // 自动选中播放列表首项：默认关闭；开启后主播端连上服务端会自动选首项并预热。
    void setAutoSelectPlaylist(bool on) noexcept { autoSelectPlaylist_ = on; }
    bool autoSelectPlaylist() const noexcept { return autoSelectPlaylist_; }
    // 断线自动重连：默认开启，关闭后连接断开即停止重试。
    void setAutoReconnect(bool on);
    bool autoReconnect() const noexcept { return autoReconnect_; }
    // 当前播放目标的素材哈希（准备中/播放中），供列表高亮。
    const std::string& currentMaterialHash() const
    {
        return controller_.preparedMaterialHash();
    }
    bool playlistPrepared() const { return controller_.prepared(); }
    // Ready 仅作上报，不阻塞起播：始终视为“已同步”。
    bool playlistAllReady() const { return true; }

    sdk::PlaybackController& controller() noexcept { return controller_; }
    const sdk::PlaybackController& controller() const noexcept { return controller_; }
    sdk::PlayerClient& client() noexcept { return controller_.client(); }
    const sdk::PlayerClient& client() const noexcept { return controller_.client(); }
    LocalMaterialLibrary& materials() noexcept { return materials_; }
    const LocalMaterialLibrary& materials() const noexcept { return materials_; }
    // 灯光文件数据集（只读展示用）。
    const LocalMaterialLibrary& lightingMaterials() const noexcept { return lightingMaterials_; }
    // 服务端下发的灯光库明细（v5.2，只读）；为空表示服务端不支持或尚未下发。
    const std::vector<protocol::LightingLibraryEntry>& lightingLibraryEntries() const noexcept
    {
        return lightingLibraryEntries_;
    }
    sdk::PlayerPortStatus playerStatus() const { return adapter_.status(); }
    // 当前播放位置与素材总时长（微秒），供播放控制条展示进度。
    protocol::PositionUs positionUs() const { return adapter_.status().positionUs; }
    // F12 调试面板：主播 / 服务端 / 本端三方时间快照（多行文本）。
    QString debugSyncText() const;
    protocol::PositionUs durationUs() const { return engine_.status().durationUs; }
    // 底层播放器实例：交给 SuperPlayer PlaybackControlBar 直接绑定。
    MediaContainer* mediaPlayer() { return engine_.mediaPlayer(); }
    // 直接播放本地文件（不经房间同步协议）：供 SharePanel AV 桥接和本地播放列表使用。
    bool playLocalFile(const QString& path, QString& error,
                       protocol::PositionUs positionUs = 0);
    bool pauseLocalPlayback();
    bool resumeLocalPlayback();
    // 本地音量/静音：先应用到本端；publishToRoom=true 时再由主播发 HostCommand 同步分播。
    // 服务端逐端设置音量走默认 false，避免把远端设置回灌成房间级命令。
    bool setMuted(bool muted, bool publishToRoom = false);
    bool setVolume(int percent, bool publishToRoom = false);
    // 本端定位/倍速：经控制器直接转发播放端口，不改会话裁决逻辑，不新增协议消息。
    bool seekTo(protocol::PositionUs positionUs);
    bool setPlaybackRate(double rate);
    // 逐帧步进（仅暂停态）：经控制器直接转发播放端口，不参与同步协议。
    bool stepFrameForward();
    bool stepFrameBackward();
    // 显示区尺寸（设备像素）：下发给解码端直接缩放出画，避免 UI 线程缩放 4K 大图。
    void setVideoOutputSize(const QSize& size);
    // GPU 直绘开关：开启后解码端跳过 CPU YUV→RGB，由界面线程上传纹理交给着色器。
    void setGpuRendering(bool enabled);
    // 渲染层回传"实际呈现面"的 8x8 灰度签名（GPU 直绘路径），供解码侧诊断做同帧比对。
    void setPresentedSignature(const QString& signature, double ptsSeconds);
    // 最近一帧的源分辨率图像（快照用）；无帧时返回空图。注意：4K 转换会阻塞调用线程。
    QImage sourceSnapshotImage();
    // 异步保存快照：源帧转换与 PNG 编码都放到工作线程执行（4K 一次可达数百毫秒），
    // 避免阻塞界面线程造成播放卡顿；完成后发 snapshotSaved。
    void saveSnapshotAsync(const QString& path);
    bool muted() const noexcept { return muted_; }
    int volume() const noexcept { return volume_; }
    // 本端是否已接入灯光：只有确认 Follow 且插件加载成功后才为 true。
    bool lightingActive() const noexcept { return lightingPlugin_ != nullptr; }
    // 供标题栏/F12 展示的灯光状态文本。
    QString lightingStatusText() const;
    // 本地播放器端口状态：UI 用它判断暂停/停止是否有意义。
    sdk::PlayerPortState playerPortState() const;
    const PlayerRuntimeConfig& config() const noexcept { return config_; }
    const std::string& lastError() const noexcept { return lastError_; }
    // 切换房间号并重新加入；0 表示由服务端自动分配空闲房间。
    void setRoomId(protocol::RoomId roomId);
    // 统一的房间切换入口（人工切房 / 被踢后回原房 / 主播离开后手动进房）。
    // 返回 false 表示当前条件不允许切换，reason 给出原因。
    bool requestRoomSwitch(protocol::RoomId roomId);
    // 播放门禁：准备中/已排期/正在播/收尾中禁止切换；空闲、已加载未播、暂停、播完允许。
    bool canSwitchRoom(QString* reason = nullptr) const;
    bool isRoomSwitchInProgress() const;
    // 被服务端移出后停在“房间外等待”，需要人工选择目标房（不自动进房）。
    bool isWaitingOutsideRoom() const;
    // 被服务端踢出后停在“已连接、未进房”，由用户/主播手动重新进入当前房间。
    bool rejoinRoom();
    // 是否已进房（Ready）；被踢出后为 false，但可能仍保持传输连接。
    bool isJoined() const { return controller_.client().isReady(); }
    // 当前目标房间号（连接成功后以服务端分配值为准）。
    protocol::RoomId roomId() const noexcept { return config_.client.roomId; }
    // 实际加入的房间号（自动分配时以服务端回执为准），未加入返回 0。
    protocol::RoomId activeRoomId() const noexcept;

    // 便于应用持久化会话；Leave/拒绝后为 0。
    protocol::Token token() const noexcept { return controller_.client().token(); }
    const protocol::Guid& sessionId() const noexcept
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
    // 房间切换状态变化：界面刷新可用性、当前房标记与提示。
    void roomSwitchStateChanged();
    void playbackStateChanged(int state, qint64 positionUs, bool firstFrameReady,
                              bool audioAvailable, bool clockQualityOk);
    void runtimeError(const QString& message);
    void clockSynced(qint64 offsetUs, quint64 rttUs);
    void videoFrameReady(const VideoFrame& frame);
    // 轮播切换保留末帧状态变化：界面层据此让渲染器固化/重绘末帧快照。
    void holdLastFrameChanged(bool hold);
    // 切换预热实例后底层 MediaContainer 实例变化：界面层需重新绑定该实例的信号。
    void mediaPlayerChanged();
    void materialUploadState(const QString& text);
    void materialDownloadState(const QString& text);
    // 素材导入（复制到本地目录）完成，ok=false 时 message 为失败原因。
    void materialImportFinished(bool ok, const QString& message);
    void materialLibraryChanged();
    void materialLibraryStatus(const QString& text);
    // 播放目标（playbackId/素材）变化，供播放列表刷新高亮。
    void playbackTargetChanged();
    // 自动播放勾选状态变化（含无素材可播时的自动取消）。
    void autoPlayChanged(bool on);
    // 循环模式变化：主播本端切换、分播跟随房间镜像时都会发出。
    void loopModeChanged(int mode);
    // 定位/变速开关变化：界面据此重新计算控制条可用性。
    void seekRateCapabilityChanged();
    // 异步快照结果（工作线程完成后回发到界面线程）。
    void snapshotSaved(bool ok, const QString& path, const QSize& size);
    // 灯光状态变化（插件加载成功/失败/运行期错误）。
    void lightingStateChanged();
    // 信号槽时间码：五字段与 UDP/MIDI 输出一致。
    void timecodeSample(double frameRate, qint64 ptsUs, qint64 wallMs, quint64 seq,
                        const QString& role);

private:
    // 房间切换状态机：切房、被踢、主播离开共用一条流程。
    enum class RoomSwitchPhase {
        None,
        Leaving,           // 正在离开旧房（等 Leave 回执/连接关闭）
        WaitingReconnect,  // 等 3 秒重连计时
        Joining,           // 已重连，正在 Join 目标房
        OutsideWaiting,    // 房间外等待（主播离开被移出），不自动进房
        Failed,            // 回滚链全部失败，等待人工选房
    };
    enum class RoomSwitchTrigger {
        User,       // 用户主动切房：去选中新房
        AdminKick,  // 管理端踢出：3 秒后自动回原房
        HostLeft,   // 主播离开：停在房间外等待，不自动回房
    };

    void onLibraryChanged() override;
    void onLibraryStatus(const std::string& message) override;
    void onUploadProgress(const std::string& materialHash, std::uint64_t offset,
                          std::uint64_t sizeBytes) override;
    void onDownloadProgress(const std::string& materialId, std::uint64_t received,
                            std::uint64_t sizeBytes, bool finished) override;
    void onMaterialOperationResult(const protocol::MaterialOperationResult& result) override;
    void onUploadAborted(const std::string& materialHash,
                         const std::string& message) override;


    struct UploadCandidate {
        QString path;
        QString name;
        std::string hash;
        std::uint64_t sizeBytes = 0;
    };
    struct UploadHashJob {
        QString path;
        int generation = 0;
    };

    void onUploadHashed(const QString& path, const std::string& hash,
                        std::uint64_t sizeBytes, bool hashOk, int generation);
    void pumpHostUploads();
    // 批量清单：哈希完成后先与服务器核对缺失项，只上传缺失内容。
    void queueUploadCandidate(const UploadCandidate& candidate);
    void flushUploadPlan();
    void onUploadPlan(const std::vector<std::string>& missingHashes);
    void releaseUploadPlan(bool uploadAll);
    // 哈希线程池：线程数固定为 CPU 核数，任务排队处理，避免逐文件建线程。
    void ensureHashPool();
    void stopHashPool();
    void hashWorkerLoop();
    void hashUploadFile(const UploadHashJob& job);
    void scanMaterialFolder(bool primeOnly);
    void resetUploadBatch();

    void tick();
    void poll();
    // 逐端音量回执：仅当服务端支持（minor>=1）时上报；同值不重复发送。
    void reportPortVolume(bool force);
    // 按“断线自动重连”配置启动/停止重连节拍（关闭时直接停掉计时器）。
    void armReconnect();
    // 切换房间：统一离开段（本地清理 + 用旧房凭证发 Leave）。
    void beginRoomLeave(RoomSwitchTrigger trigger, protocol::RoomId targetRoomId);
    // Leave 落定后提交目标房号，进入 3 秒重连。
    void enterAfterLeave();
    // 切房失败回滚：原房 → 自动房 → 停止并提示手动选房。
    void beginRoomSwitchRollback();
    // Join 成功：提交当前房号、落盘并清空切换状态。
    void markRoomJoined(protocol::RoomId roomId);
    // 仅在 Join 成功后写回 ini，避免失败切换污染配置。
    void persistRoomId(protocol::RoomId roomId);
    // 主播离开被移出：停在房间外等待，不自动进房。
    void enterOutsideWaiting(const QString& reasonText);
    // 进房前置检查：本地清单文件是否全部存在（存在则直接进房）。
    bool localLibraryComplete();
    // 启动前置检查：素材库全部就绪（下载/校验完成）后才允许起播/参与轮次。
    void pumpMaterialStartupCheck();
    // 主播启动时自动选中播放列表首项（只预热，不播放）。
    void maybeAutoSelectPlaylist();
    // 自动播放：就绪后自动起播；预热超时则跳过异常素材。
    void maybeAutoPlay();
    // 播完续播的结果：Issued=已发出选择；Retry=可重试失败；NotNeeded=无需推进。
    enum class AdvanceOutcome { Issued, Retry, NotNeeded };
    // 播放自然结束：按循环模式决定重播/下一项，预热后由服务端自动续播。
    AdvanceOutcome tryAdvancePlaylist();
    // 打开续播重试开关（失败不放弃，由 pumpAdvance 退避重试）。
    void armAdvance();
    void pumpAdvance(protocol::MonoUs nowUs);
    // 按调用次数做指数退避；已发出但被拒的续播走这里，避免清零退避形成重试风暴。
    void scheduleAdvanceRetry(protocol::MonoUs nowUs);
    // 主播播放态聚合：状态变化时立即上报，播放中每秒刷新位置，服务器持有内存副本。
    void maybeReportPlaybackSnapshot(const sdk::PlayerPortStatus& status, bool force);
    // 主播快照随房间存亡：进房创建、出房销毁（清空上报节流与终态记录）。
    void resetHostSnapshotState();
    // 构造门面配置，注入“仅 Follow 时惰性接入灯光”的 Prepare 钩子。
    sdk::PlaybackControllerConfig makeControllerConfig();
    // 确认 Follow 后才加载灯光插件；失败只记录原因，不影响播放。
    void ensureLighting();
    void destroyLighting();
    // 灯光目录同步落地后，把缓存中的文件按原名复制到灯光源目录并注册进 SDK。
    void syncLightingFiles();
    void maybeClockSync();
    // 1Hz 帧遥测日志：把本端实际呈现帧的 PTS/呈现时延/计数写入 [Sync][frame]。
    void maybeLogFrameSample();
    protocol::MonoUs localNow() const;
    protocol::MonoUs hostNow() const;

    PlayerRuntimeConfig config_;
    SuperPlayerEngine engine_;
    SuperPlayerAdapter adapter_;
    // 时间码外发：三路可配置，单路失败不影响其它路。
    std::unique_ptr<TimecodeOutputHub> timecodeOutputs_;
    std::uint64_t timecodeSeq_ = 0;
    LocalMaterialLibrary materials_;
    // 下载进度日志/回显按 5% 步进，避免每块都刷新界面。
    std::map<std::string, int> downloadProgressShown_;
    // 灯光目录复用同一个文件通道，只是数据集(kind=1)与缓存根目录不同。
    LocalMaterialLibrary lightingMaterials_;

    class LightingLibraryListener final : public fileserver::IFileClientListener {
    public:
        explicit LightingLibraryListener(PlayerRuntime& owner) : owner_(owner) {}
        void onLibraryChanged() override;
        void onLibraryStatus(const std::string& message) override;
        void onDownloadProgress(const std::string& materialId,
                                std::uint64_t received,
                                std::uint64_t sizeBytes,
                                bool finished) override;

    private:
        PlayerRuntime& owner_;
    };
    LightingLibraryListener lightingListener_;
    std::set<std::string> materializedLighting_;
    sdk::QtTcpClientTransport transport_;
    sdk::PlaybackController controller_;
    // 灯光插件：只在 Follow 路径按需加载，Sync-Lock 保持为空。
    std::unique_ptr<QLibrary> lightingLibrary_;
    const sdk::LightingPlugin* lightingPlugin_ = nullptr;
    bool lightingAttempted_ = false;
    std::string lastLightingError_;
    QTimer pumpTimer_;
    protocol::MonoUs lastLocalLibraryRefreshUs_ = 0;
    // 服务器尚未就绪时自动重连，连上后由 FileClient 全量同步素材目录。
    QTimer reconnectTimer_;
    // 批量上传：哈希交给固定线程池，上传通道按素材数量并发。
    std::vector<std::thread> hashWorkers_;
    std::deque<UploadHashJob> hashJobs_;
    std::mutex hashMutex_;
    std::condition_variable hashCv_;
    bool hashPoolStop_ = false;
    int uploadGeneration_ = 0;
    int uploadHashOutstanding_ = 0;
    std::deque<UploadCandidate> uploadReady_;
    // 在途上传按内容哈希索引，服务器结果与进度都以此对应具体素材。
    std::map<std::string, UploadCandidate> uploadInFlight_;
    // 已算好哈希、等待服务器批量回执的素材；确认缺失后才进入上传队列。
    std::map<std::string, UploadCandidate> uploadPlanned_;
    std::vector<std::string> planRequestHashes_;
    QTimer uploadPlanTimer_;
    QTimer uploadPlanTimeout_;
    bool planPending_ = false;
    bool fileChannelReady_ = false;
    // 文件通道最近一次失败原因：相同原因只记一次，避免 2 秒重连刷屏。
    std::string lastFileChannelError_;
    int uploadBatchTotal_ = 0;
    int uploadBatchFinished_ = 0;
    // 本地素材目录仅在导入动作完成后同步一次。
    std::map<QString, qint64> materialFolderSnapshot_;
    bool materialFolderPrimed_ = false;
    std::thread usbCopyThread_;
    bool usbImportRunning_ = false;
    std::thread importCopyThread_;
    bool importCopyRunning_ = false;

    bool running_ = false;
    bool muted_ = false;
    int volume_ = 100;
    // 服务端灯光库明细（v5.2）。
    std::vector<protocol::LightingLibraryEntry> lightingLibraryEntries_;
    // 逐端音量上报去重：记录最近一次成功上报的值。
    bool portVolumeReported_ = false;
    std::uint8_t lastPortVolume_ = 100;
    bool lastPortMuted_ = false;
    sdk::ClientState lastClientState_ = sdk::ClientState::Idle;
    // 连接/握手计时：超时未进入 Ready 时强制重连，避免无限“握手中”。
    protocol::MonoUs clientStateSinceUs_ = 0;
    // 加入起播计时：从加入成功到本地真正出画，用于验证 500ms 目标。
    protocol::MonoUs joinStartedAtUs_ = 0;
    bool joinStartLogged_ = false;
    sdk::PlayerPortState lastPlayerState_ = sdk::PlayerPortState::Idle;
    bool lastFirstFrameReady_ = false;
    bool lastAudioAvailable_ = false;
    bool lastClockQualityOk_ = false;
    protocol::PositionUs lastPositionUs_ = 0;
    qint64 lastSnapshotMonoUs_ = 0;
    // 上次检查过的时间位置：用于判断是否跨过 I 帧触发全量上报。
    protocol::PositionUs lastSnapshotCheckPositionUs_ = 0;
    // 进房状态机：FileCheck=检查本地文件，FileSync=进房后同步缺失文件，InRoom=可参与轮次。
    enum class StartupPhase { FileCheck, FileSync, InRoom };
    StartupPhase startupPhase_ = StartupPhase::FileCheck;
    // 启动检查状态：素材未全部就绪前不选中、不起播。
    bool materialCheckDone_ = false;
    protocol::MonoUs materialCheckRetryAtUs_ = 0;
    protocol::MonoUs materialCheckStatusAtUs_ = 0;
    // 文件同步完成后的进房连接重试节流。
    protocol::MonoUs joinRetryAtUs_ = 0;
    // 下载信息展示：整体进度与速度采样。
    protocol::MonoUs progressSampleAtUs_ = 0;
    std::uint64_t progressSampleBytes_ = 0;
    double downloadBytesPerSec_ = 0.0;
    // 播放列表状态：自动选中去重、循环模式、显式停止标记。
    bool autoSelectAttempted_ = false;
    std::string autoSelectHash_;
    // 上次记录的素材库内容签名：同步期逐项刷新时避免日志刷屏。
    QString materialSignature_;
    bool suppressAutoAdvance_ = false;
    int loopMode_ = 1;
    // 自动播放状态：本轮已起播的 playbackId、预热看门狗、失败跳过集合。
    bool autoPlay_ = false;
    // 自动选首项开关：默认关闭，避免启动即预热并通过 Follow 调度自动起播。
    bool autoSelectPlaylist_ = false;
    bool autoReconnect_ = true;
    // 被服务端踢出后：重连只建链不进房，直到用户/主播手动重新进房。
    bool kicked_ = false;

    RoomSwitchPhase roomSwitchPhase_ = RoomSwitchPhase::None;
    RoomSwitchTrigger roomSwitchTrigger_ = RoomSwitchTrigger::User;
    protocol::RoomId switchSourceRoomId_ = 0;
    protocol::RoomId switchTargetRoomId_ = 0;
    protocol::MonoUs roomSwitchPhaseSinceUs_ = 0;
    // 0=未回滚；1=已回原房；2=已回自动房；3=失败
    int roomSwitchRollbackStage_ = 0;
    // 实际已加入的房间号；切房/被移出后清零，仅在 Join Ok 后更新。
    protocol::RoomId joinedRoomId_ = 0;
    // 下次重连是否自动进房：主播离开被移出/房间外等待时为 false。
    bool reconnectJoin_ = true;
    protocol::PlaybackId autoPlayIssuedFor_ = 0;
    protocol::PlaybackId autoPlayWatchPlayback_ = 0;
    protocol::MonoUs autoPlayDeadlineUs_ = 0;
    protocol::MonoUs autoPlayAttemptUs_ = 0;
    std::string autoPlayTargetHash_;
    // 最近一次实际请求播放的列表序号：素材打开失败时 preparedHash 为空、
    // 服务端指针也可能未推进，用它保证"失败后从下一项继续"而不是回绕到首项。
    int lastIssuedIndex_ = -1;
    std::set<std::string> autoPlaySkipped_;
    protocol::PlaybackId lastPlaybackId_ = 0;
    // 播完续播：失败后按退避重试，直到选出下一项或出现新的轮次/人工操作。
    bool advancePending_ = false;
    protocol::MonoUs advanceRetryAtUs_ = 0;
    int advanceAttempts_ = 0;
    std::string lastPreparedHash_;
    // 服务端当前是否认为在播放；用于补发一次停止终态快照。
    bool lastSnapshotReportedPlaying_ = false;
    // 分播镜像状态日志去重。
    bool mirrorLogged_ = false;
    int lastMirrorLoop_ = 1;
    bool lastMirrorAuto_ = false;
    // 起播/恢复后给服务器提交 Scheduled 留出时间，避免首帧快照被拒。
    protocol::MonoUs snapshotGraceUntilUs_ = 0;
    std::string lastError_;
    protocol::MonoUs lastClockSyncUs_ = 0;
    // [Sync][frame] 日志限流（1Hz）。
    protocol::MonoUs lastFrameLogUs_ = 0;
    // 回退开关：SYNC_LEGACY_CLOCK_DOMAIN=1 时保持旧时钟域行为。
    bool legacyClockDomain_ = false;
    bool clockEmitted_ = false;
    std::int64_t lastClockOffsetUs_ = 0;
    std::uint64_t lastClockRttUs_ = 0;
};

} // namespace syncplayer::player
