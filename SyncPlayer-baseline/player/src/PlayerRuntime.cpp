#include "syncplayer/player/PlayerRuntime.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QPointer>
#include <QSettings>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <set>
#include <thread>
#include <utility>
#include <variant>

#include <QLibrary>

#include "mediacontainer.h"
#include "syncplayer/log/Log.h"
#include "syncplayer/model/SyncState.h"
#include "syncplayer/player/media/IVideoDecoder.h"
#include "syncplayer/protocol/RoomSwitchFeature.h"
#include "syncplayer/player/timecode/MidiTimecodeOutput.h"
#include "syncplayer/player/timecode/SlotTimecodeOutput.h"
#include "syncplayer/player/timecode/UdpTimecodeOutput.h"
#include "syncplayer/sdk/FeatureGates.h"
#include "syncplayer/sdk/OutputMirror.h"
#include "syncplayer/sdk/PlaylistOrder.h"
#include "syncplayer/sdk/Sha256.h"

namespace syncplayer::player {
namespace {

// 加入会话最长等待时间：超时后主动断开重连，避免客户端永久停在握手中。
constexpr protocol::MonoUs kJoinTimeoutUs = 10'000'000;
// 自动播放：单次预热（含分播就绪）最长等待，超时视为异常素材并跳过。
constexpr protocol::MonoUs kAutoPlayReadyTimeoutUs = 15'000'000;
// 自动起播命令失败后的重试间隔。
constexpr protocol::MonoUs kAutoPlayRetryIntervalUs = 500'000;
// 播完自动续播失败后的重试：500ms 起指数退避，最长 2s，不放弃。
constexpr protocol::MonoUs kAdvanceRetryBaseUs = 500'000;
constexpr protocol::MonoUs kAdvanceRetryMaxUs = 2'000'000;

protocol::MonoUs steadyNowUs()
{
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

QString utf8(const std::string& value)
{
    return QString::fromUtf8(value.data(), static_cast<int>(value.size()));
}

QString cacheDirectory(const sdk::FileMaterialStoreConfig& config)
{
    const QString path = utf8(config.cacheDirectory);
    QDir().mkpath(path);
    return path;
}

std::string nativePath(const QString& path)
{
    return QFile::encodeName(path).toStdString();
}

QString lightingRoot(const PlayerLightingConfig& lighting,
                     const sdk::FileMaterialStoreConfig& material)
{
    QString path = utf8(lighting.sourceDirectory);
    if (path.isEmpty()) {
        path = QDir(cacheDirectory(material)).filePath(QStringLiteral("lighting"));
    }
    path = QDir::cleanPath(path);
    QDir().mkpath(path);
    return path;
}

QString lightingCacheRoot(const PlayerLightingConfig& lighting,
                          const sdk::FileMaterialStoreConfig& material)
{
    QString path = utf8(lighting.cacheDirectory);
    if (path.isEmpty()) {
        path = QDir(lightingRoot(lighting, material)).filePath(QStringLiteral(".cache"));
    }
    path = QDir::cleanPath(path);
    QDir().mkpath(path);
    return path;
}

// 把播放端配置映射为上报给服务端的结构化配置（字段与 player.ini 一致）。
model::ClientConfig makeClientConfig(const PlayerRuntimeConfig& config)
{
    model::ClientConfig out;
    out.serverHost = config.serverHost;
    out.serverPort = config.serverPort;
    out.serverBackupPort = config.serverBackupPort;
    out.filePort = config.filePort;
    out.materialSourceDirectory = config.material.sourceDirectory;
    out.materialCacheDirectory = cacheDirectory(config.material).toStdString();
    out.enableLighting = config.enableLighting;
    out.lightingSourceDirectory = config.lighting.sourceDirectory;
    out.lightingCacheDirectory = config.lighting.cacheDirectory;
    out.lightingTargets.reserve(config.lightingOutput.targets.size());
    for (const PlayerLightingOutputConfig::Target& target : config.lightingOutput.targets) {
        model::LightingTargetConfig entry;
        entry.host = target.host;
        entry.port = target.port;
        out.lightingTargets.push_back(std::move(entry));
    }
    out.lightingDefaultPort = config.lightingOutput.defaultPort;
    out.dmxPortName = config.lightingOutput.dmxPortName;
    out.dmxBaudRate = config.lightingOutput.dmxBaudRate;
    out.dmxUniverse = config.lightingOutput.dmxUniverse;
    out.blackoutOnStop = config.lightingOutput.blackoutOnStop;
    out.timecodeEnabled = config.timecode.enabled;
    out.timecodeIp = config.timecode.ip;
    out.timecodePort = config.timecode.port;
    out.timecodeOutputs = config.timecode.outputs;
    out.timecodeMidiDevice = config.timecode.midiDevice;
    out.manualSwitchEnabled = config.manualSwitchEnabled;
    out.replicaControlEnabled = config.replicaControlEnabled;
    out.seekEnabled = config.seekEnabled;
    out.rateEnabled = config.rateEnabled;
    out.snapshotIntervalMs =
        static_cast<std::uint32_t>(config.snapshotIntervalUs / 1000);
    out.snapshotKeyframeTrigger = config.snapshotKeyframeTrigger;
    out.pumpIntervalMs = static_cast<std::uint32_t>(config.pumpIntervalMs);
    out.timecodeIntervalMs =
        static_cast<std::uint32_t>(config.controller.timecodeIntervalUs / 1000);
    out.clockSyncIntervalMs =
        static_cast<std::uint32_t>(config.clockSyncIntervalUs / 1000);
    out.videoDecode = videoDecodePolicyName(videoDecodePolicy());
    return out;
}

PlayerRuntimeConfig withClientConfigJson(PlayerRuntimeConfig config)
{
    config.client.configJson = makeClientConfig(config).toJson();
    return config;
}

QString materialName(const LocalMaterialLibrary& materials, const std::string& hash)
{
    const QString requested = utf8(hash);
    for (const fileserver::MaterialView& view : materials.materials()) {
        if (requested.compare(utf8(view.entry.sha256), Qt::CaseInsensitive) == 0) {
            return utf8(view.entry.materialId);
        }
    }
    return requested.left(12);
}

bool isMediaFile(const QString& path)
{
    static const QStringList extensions{
        QStringLiteral("mp4"), QStringLiteral("mkv"), QStringLiteral("mov"),
        QStringLiteral("avi"), QStringLiteral("mp3"), QStringLiteral("wav"),
        QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
        QStringLiteral("m4v"), QStringLiteral("flac"), QStringLiteral("aac"),
    };
    return extensions.contains(QFileInfo(path).suffix().toLower());
}

QStringList expandMaterialInputs(const QStringList& inputs)
{
    QStringList files;
    for (const QString& input : inputs) {
        const QFileInfo info(input);
        if (info.isDir()) {
            QDirIterator iterator(info.absoluteFilePath(), QDir::Files | QDir::NoSymLinks,
                                  QDirIterator::Subdirectories);
            while (iterator.hasNext()) {
                const QString path = iterator.next();
                if (isMediaFile(path)) {
                    files.push_back(path);
                }
            }
        } else if (info.isFile()) {
            files.push_back(info.absoluteFilePath());
        }
    }
    files.removeDuplicates();
    return files;
}

} // namespace

sdk::PlaybackControllerConfig PlayerRuntime::makeControllerConfig()
{
    sdk::PlaybackControllerConfig config = config_.controller;
    config.prepareHook = [this](const protocol::Prepare& prepare) {
        // 只有确认 Follow 才接入灯光；Sync-Lock 始终把指针置空。
        if (prepare.syncStrictness != 0) {
            controller_.bindLighting(nullptr, nullptr);
            return;
        }
        ensureLighting();
        if (lightingPlugin_ != nullptr) {
            controller_.bindLighting(
                lightingPlugin_->materialPort(lightingPlugin_->context),
                lightingPlugin_->playerPort(lightingPlugin_->context));
        } else {
            controller_.bindLighting(nullptr, nullptr);
        }
    };
    return config;
}

void PlayerRuntime::ensureLighting()
{
    if (lightingAttempted_) {
        return;
    }
    lightingAttempted_ = true;
    if (!config_.enableLighting || config_.lighting.sourceDirectory.empty() ||
        config_.lighting.cacheDirectory.empty()) {
        lastLightingError_ = "灯光未启用";
        return;
    }
    auto library = std::make_unique<QLibrary>(
        QDir(QCoreApplication::applicationDirPath())
            .filePath(QString::fromLatin1(sdk::kLightingPluginFileName)));
    if (!library->load()) {
        lastLightingError_ = "灯光插件加载失败：" + library->errorString().toStdString();
        SP_LOG_WARN(QStringLiteral("Lighting"), utf8(lastLightingError_));
        emit lightingStateChanged();
        return;
    }
    auto create = reinterpret_cast<sdk::LightingPluginCreateFn>(
        library->resolve(sdk::kLightingPluginCreateSymbol));
    if (create == nullptr) {
        library->unload();
        lastLightingError_ = "灯光插件缺少导出符号";
        SP_LOG_WARN(QStringLiteral("Lighting"), utf8(lastLightingError_));
        emit lightingStateChanged();
        return;
    }
    // 先接管库所有权：确保插件代码在使用期间不会因局部对象析构而被卸载。
    lightingLibrary_ = std::move(library);
    const PlayerLightingOutputConfig& output = config_.lightingOutput;
    sdk::LightingPluginConfig pluginConfig;
    pluginConfig.sourceDirectory = config_.lighting.sourceDirectory.c_str();
    pluginConfig.cacheDirectory = config_.lighting.cacheDirectory.c_str();
    pluginConfig.artnetHost =
        output.targets.empty() ? nullptr : output.targets.front().host.c_str();
    pluginConfig.artnetPort =
        output.targets.empty() ? output.defaultPort : output.targets.front().port;
    pluginConfig.dmxPortName = output.dmxPortName.c_str();
    pluginConfig.dmxBaudRate = output.dmxBaudRate;
    pluginConfig.dmxUniverse = output.dmxUniverse;
    pluginConfig.blackoutOnStop = output.blackoutOnStop;
    const sdk::LightingPlugin* plugin = create(&pluginConfig);
    if (plugin == nullptr || plugin->materialPort == nullptr || plugin->playerPort == nullptr) {
        if (plugin != nullptr && plugin->destroy != nullptr) {
            plugin->destroy(plugin->context);
        }
        lightingLibrary_->unload();
        lightingLibrary_.reset();
        lastLightingError_ = "灯光插件初始化失败";
        SP_LOG_WARN(QStringLiteral("Lighting"), utf8(lastLightingError_));
        emit lightingStateChanged();
        return;
    }
    lightingPlugin_ = plugin;
    const char* version =
        plugin->sdkVersion != nullptr ? plugin->sdkVersion() : "unknown";
    SP_LOG_INFO(QStringLiteral("Lighting"),
                QStringLiteral("灯光已接入：artnet_sdk=%1").arg(QString::fromLatin1(version)));
    emit lightingStateChanged();
}

void PlayerRuntime::destroyLighting()
{
    controller_.bindLighting(nullptr, nullptr);
    if (lightingPlugin_ != nullptr) {
        if (lightingPlugin_->destroy != nullptr) {
            lightingPlugin_->destroy(lightingPlugin_->context);
        }
        lightingPlugin_ = nullptr;
    }
    if (lightingLibrary_ != nullptr) {
        lightingLibrary_->unload();
        lightingLibrary_.reset();
    }
}

void PlayerRuntime::syncLightingFiles()
{
    if (config_.lighting.sourceDirectory.empty() || !config_.enableLighting) {
        return;
    }
    const QString root = lightingRoot(config_.lighting, config_.material);
    // 镜像删除：本地已落地但服务端列表里已不存在的灯光文件要删掉，并同步移出插件
    // 播放列表，做到不重启也一致（删除不依赖下载队列）。
    {
        std::set<std::string> currentIds;
        for (const fileserver::MaterialView& view : lightingMaterials_.materials()) {
            currentIds.insert(view.entry.materialId);
        }
        bool removedAny = false;
        for (auto it = materializedLighting_.begin(); it != materializedLighting_.end();) {
            if (currentIds.count(*it) != 0) {
                ++it;
                continue;
            }
            const QString target = QDir(root).filePath(utf8(*it));
            QFile::remove(target);
            if (lightingPlugin_ != nullptr) {
                sdk::ILightingPlayerPort* port =
                    lightingPlugin_->playerPort(lightingPlugin_->context);
                if (port != nullptr && !port->removeFile(nativePath(target))) {
                    SP_LOG_WARN(QStringLiteral("Lighting"),
                                QStringLiteral("灯光文件移出播放列表失败：%1 %2")
                                    .arg(target)
                                    .arg(utf8(port->lastError())));
                }
            }
            it = materializedLighting_.erase(it);
            removedAny = true;
        }
        if (removedAny) {
            SP_LOG_INFO(QStringLiteral("Lighting"),
                        QStringLiteral("灯光库镜像删除已同步插件播放列表"));
            emit lightingStateChanged();
        }
    }
    int registered = 0;
    for (const fileserver::MaterialView& view : lightingMaterials_.materials()) {
        const std::string& materialId = view.entry.materialId;
        // 以素材 id（即落地文件名）为键，SDK 按素材名匹配。
        if (materializedLighting_.count(materialId) != 0) {
            continue;
        }
        sdk::MaterialSpec spec;
        spec.materialId = view.entry.materialId;
        spec.sha256 = view.entry.sha256;
        spec.sizeBytes = view.entry.sizeBytes;
        std::string cached;
        if (!lightingMaterials_.lookup(spec, cached)) {
            continue;
        }
        const QString target = QDir(root).filePath(utf8(view.entry.materialId));
        const QString temp = target + QStringLiteral(".tmp");
        QFile::remove(temp);
        if (!QFile::copy(QString::fromStdString(cached), temp)) {
            SP_LOG_WARN(QStringLiteral("Lighting"),
                        QStringLiteral("灯光文件落地失败：%1").arg(target));
            continue;
        }
        QFile::remove(target);
        if (!QFile::rename(temp, target)) {
            QFile::remove(temp);
            SP_LOG_WARN(QStringLiteral("Lighting"),
                        QStringLiteral("灯光文件替换失败：%1").arg(target));
            continue;
        }
        materializedLighting_.insert(materialId);
        // 边收边加载：先确保插件存在（首次会整体预加载目录），再增量注册该文件。
        ensureLighting();
        if (lightingPlugin_ != nullptr) {
            sdk::ILightingPlayerPort* port =
                lightingPlugin_->playerPort(lightingPlugin_->context);
            if (port == nullptr || !port->registerFile(nativePath(target))) {
                SP_LOG_WARN(QStringLiteral("Lighting"),
                            QStringLiteral("灯光文件注册失败：%1 %2")
                                .arg(target)
                                .arg(utf8(port != nullptr ? port->lastError()
                                                          : std::string("no player port"))));
            } else {
                ++registered;
            }
        }
    }
    if (registered > 0) {
        SP_LOG_INFO(QStringLiteral("Lighting"),
                    QStringLiteral("边收边注册灯光文件 %1 个").arg(registered));
        emit lightingStateChanged();
    }
}

void PlayerRuntime::LightingLibraryListener::onLibraryChanged()
{
    owner_.syncLightingFiles();
}

void PlayerRuntime::LightingLibraryListener::onLibraryStatus(const std::string& message)
{
    SP_LOG_INFO(QStringLiteral("Lighting"),
                QStringLiteral("灯光文件同步：%1").arg(utf8(message)));
}

void PlayerRuntime::LightingLibraryListener::onDownloadProgress(
    const std::string& materialId,
    std::uint64_t received,
    std::uint64_t sizeBytes,
    bool finished)
{
    if (!finished) {
        return;
    }
    SP_LOG_INFO(QStringLiteral("Lighting"),
                QStringLiteral("灯光文件下载完成：%1 (%2/%3)")
                    .arg(utf8(materialId))
                    .arg(received)
                    .arg(sizeBytes));
    owner_.syncLightingFiles();
}

PlayerRuntime::PlayerRuntime(PlayerRuntimeConfig config, QObject* parent)
    : QObject(parent)
    , config_(withClientConfigJson(std::move(config)))
    , engine_()
    , adapter_(engine_,
               [this] { return localNow(); },
               [this] { return hostNow(); },
               config_.adapter)
    , materials_(cacheDirectory(config_.material))
    , lightingMaterials_(lightingCacheRoot(config_.lighting, config_.material))
    , lightingListener_(*this)
    , transport_(QString::fromStdString(config_.serverHost), config_.serverPort)
    , controller_(config_.client, adapter_, materials_, makeControllerConfig())
    , pumpTimer_(this)
{
    {
        const char* legacy = std::getenv("SYNC_LEGACY_CLOCK_DOMAIN");
        legacyClockDomain_ = legacy != nullptr && std::string(legacy) == "1";
    }
    // 素材文件由独立 sp_fileserver 同步到本地目录，播放器只读。
    engine_.setFrameCallback([this](const VideoFrame& frame) {
        emit videoFrameReady(frame);
        // 时间码外发：每个呈现帧一个样本，三路共用同一 seq 与五字段。
        if (timecodeOutputs_ && timecodeOutputs_->running()) {
            const MediaContainer* player = engine_.mediaPlayer();
            TimecodeSample sample;
            sample.frameRate = player != nullptr ? player->frameRate() : 0.0;
            sample.ptsUs = static_cast<std::int64_t>(frame.pts * 1'000'000.0 + 0.5);
            sample.wallMs = QDateTime::currentMSecsSinceEpoch();
            sample.seq = ++timecodeSeq_;
            sample.role = config_.client.role == protocol::Role::Host ? "host" : "replica";
            sample.rate = player != nullptr ? player->rate() : 1.0;
            timecodeOutputs_->submit(sample);
            // 主路径可观测性：每秒抽样一条，确认五字段正在随帧推进。
            if (sample.seq % 30 == 0) {
                SP_LOG_INFO(QStringLiteral("Timecode"),
                            QStringLiteral("slot 五字段 role=%1 frameRate=%2 ptsUs=%3 wallMs=%4 seq=%5")
                                .arg(QString::fromStdString(sample.role))
                                .arg(sample.frameRate, 0, 'f', 3)
                                .arg(sample.ptsUs)
                                .arg(sample.wallMs)
                                .arg(sample.seq));
            }
        }
    });
    engine_.setActivePlayerChangedCallback([this] { emit mediaPlayerChanged(); });
    // 轮播切换保留末帧：适配器收到会话的 hold 通知后转给界面，由渲染器固化末帧快照。
    adapter_.setHoldFrameHandler([this](bool hold) { emit holdLastFrameChanged(hold); });
    transport_.setBackupPort(config_.serverBackupPort);
    materials_.setListener(&controller_);
    materials_.setLibraryListener(this);
    lightingMaterials_.setLibraryListener(&lightingListener_);
    controller_.attachTransport(transport_);
    // 同步诊断日志出口：把 [Sync] 打点转入统一日志中心，可按角色与时间对齐。
    controller_.setLogHandler([](const std::string& line) {
        SP_LOG_INFO(QStringLiteral("Sync"), utf8(line));
    });
    // 主播被拒（房间已有主播占槽）属于配置冲突：停止重连并提示，避免无限重试。
    // 分播端被拒通常是服务端重启后的残留会话/瞬时冲突，必须继续按节奏重连，
    // 否则会永久停在“已断开”，无法自愈。
    controller_.setJoinRejectedHandler([this](protocol::JoinResultCode code) {
        const bool inSwitch = roomSwitchPhase_ == RoomSwitchPhase::Leaving ||
            roomSwitchPhase_ == RoomSwitchPhase::WaitingReconnect ||
            roomSwitchPhase_ == RoomSwitchPhase::Joining;
        const QString roomText = config_.client.roomId == protocol::kAutoRoomId
            ? QStringLiteral("自动分配的房间")
            : QStringLiteral("房间 %1").arg(config_.client.roomId);

        if (inSwitch) {
            const bool windowRetry =
                config_.client.role == protocol::Role::Replica &&
                (code == protocol::JoinResultCode::JoinWindowClosed ||
                 code == protocol::JoinResultCode::JoinRoundActive ||
                 code == protocol::JoinResultCode::RoomNotOpened);
            if (windowRetry) {
                // R-19/F-08：轮询已交给服务端会话层异步执行；客户端只等结果，不再自建 3 秒轮询。
                roomSwitchPhase_ = RoomSwitchPhase::WaitingReconnect;
                roomSwitchPhaseSinceUs_ = steadyNowUs();
                reconnectJoin_ = false;
                reconnectTimer_.stop();
                const QString message =
                    code == protocol::JoinResultCode::JoinWindowClosed
                    ? QStringLiteral("%1的加入窗口已关闭，已交由服务端自动寻找有空位的房间")
                          .arg(roomText)
                    : code == protocol::JoinResultCode::RoomNotOpened
                    ? QStringLiteral("%1未开放（主播未进房），已交由服务端自动寻找有空位的房间")
                          .arg(roomText)
                    : QStringLiteral("%1当前轮次正在播放，已交由服务端自动寻找有空位的房间")
                          .arg(roomText);
                lastError_ = message.toStdString();
                SP_LOG_WARN(QStringLiteral("Network"), message);
                emit runtimeError(message);
                return;
            }
            // 其余拒绝：不退出，按 3 秒轮询任意有空位的房间。
            beginRoomSwitchRollback();
            return;
        }

        // 非切换流程：断线（SessionOffline）不轮询，等待重连；其余拒绝一律轮询任意空位房。
        if (code == protocol::JoinResultCode::SessionOffline) {
            reconnectTimer_.stop();
        } else if (running_ && config_.client.role == protocol::Role::Host) {
            // 主播仍保持既有重连节奏；分播的轮询已交给服务端会话层，只等推送。
            reconnectJoin_ = true;
            config_.client.roomId = protocol::kAutoRoomId;
            controller_.client().setRoomId(protocol::kAutoRoomId);
            armReconnect();
        }
        QString message;
        if (code == protocol::JoinResultCode::SessionFull ||
            code == protocol::JoinResultCode::ResumeRequired) {
            message = config_.client.role == protocol::Role::Host
                ? QStringLiteral("%1已被其他主播占用（一个房间只能有一个主播），请更换房间号")
                      .arg(roomText)
                : code == protocol::JoinResultCode::SessionFull
                ? QStringLiteral("%1已满，已交由服务端自动寻找有空位的房间").arg(roomText)
                : QStringLiteral("%1存在冲突会话，无法加入").arg(roomText);
        } else if (code == protocol::JoinResultCode::NotLeader) {
            message = QStringLiteral("服务端尚未就绪，请稍后重试");
        } else if (code == protocol::JoinResultCode::RoomNotFound) {
            message = QStringLiteral("%1不存在，请选择服务端已配置的房间").arg(roomText);
        } else if (code == protocol::JoinResultCode::JoinWindowClosed) {
            message = config_.client.role == protocol::Role::Replica
                ? QStringLiteral("%1的加入窗口已关闭，已交由服务端自动寻找有空位的房间")
                      .arg(roomText)
                : QStringLiteral("%1的加入窗口已关闭").arg(roomText);
        } else if (code == protocol::JoinResultCode::JoinRoundActive) {
            message = config_.client.role == protocol::Role::Replica
                ? QStringLiteral("%1当前轮次正在播放，已交由服务端自动寻找有空位的房间")
                      .arg(roomText)
                : QStringLiteral("%1当前轮次正在播放").arg(roomText);
        } else if (code == protocol::JoinResultCode::RoomNotOpened &&
                   config_.client.role == protocol::Role::Replica) {
            message = QStringLiteral("%1未开放，已交由服务端自动寻找有空位的房间")
                          .arg(roomText);
        } else if (code == protocol::JoinResultCode::SessionOffline) {
            message = QStringLiteral("当前会话不在线，%1 的加入请求已被拒绝")
                          .arg(roomText);
        } else {
            message = QStringLiteral("加入%1被拒绝（错误码 %2）")
                          .arg(roomText)
                          .arg(static_cast<int>(code));
        }
        lastError_ = message.toStdString();
        SP_LOG_WARN(QStringLiteral("Network"), message);
        emit runtimeError(message);
    });
    // 服务端远程调整本端音量（逐端）：应用后立即回执，服务端表格随动。
    controller_.setPortVolumeHandler([this](int volume, bool muted) {
        setVolume(volume);
        setMuted(muted);
    });
    // 服务端手动触发的灯光复位：本层只把命令转给灯光 SDK，不定义复位语义。
    controller_.setLightingResetHandler([this]() {
        if (lightingPlugin_ == nullptr) {
            SP_LOG_WARN(QStringLiteral("Lighting"),
                        QStringLiteral("收到灯光复位命令，但灯光未启用/未加载，已忽略"));
            return;
        }
        sdk::ILightingPlayerPort* port =
            lightingPlugin_->playerPort(lightingPlugin_->context);
        if (port == nullptr) {
            SP_LOG_WARN(QStringLiteral("Lighting"),
                        QStringLiteral("收到灯光复位命令，但灯光回放端口不可用，已忽略"));
            return;
        }
        if (!port->resetToInitialState()) {
            SP_LOG_WARN(QStringLiteral("Lighting"),
                        QStringLiteral("灯光复位命令转发 SDK 失败：%1")
                            .arg(utf8(port->lastError())));
            return;
        }
        SP_LOG_INFO(QStringLiteral("Lighting"),
                    QStringLiteral("已将灯光复位命令转交灯光 SDK"));
    });
    // 踢出/主播离开：与主动切房共用一条离开流程，只是停机后的去向不同。
    controller_.setKickedHandler([this](std::uint8_t reason) {
        // 并发边界：用户已主动离房（Leaving）时收到“主播离开”，以用户切换目标为准。
        if (reason == 2 && roomSwitchPhase_ == RoomSwitchPhase::Leaving &&
            roomSwitchTrigger_ == RoomSwitchTrigger::User) {
            SP_LOG_INFO(QStringLiteral("Network"),
                        QStringLiteral("离房途中收到主播离开通知，继续前往已选目标房间"));
            return;
        }
        const protocol::RoomId original =
            joinedRoomId_ != 0 ? joinedRoomId_ : config_.client.roomId;
        // 服务端状态优先：切换途中被踢，取消原切换目标。
        switchSourceRoomId_ = original;
        roomSwitchRollbackStage_ = 0;
        if (reason == 2) {
            // 主播离开导致被移出：踢房不等于断线，会话层保留连接并异步轮询，客户端只等结果。
            kicked_ = true;
            roomSwitchPhase_ = RoomSwitchPhase::WaitingReconnect;
            roomSwitchPhaseSinceUs_ = steadyNowUs();
            const QString message =
                QStringLiteral("主播已离开房间，已交由服务端自动寻找有空位的房间");
            lastError_ = message.toStdString();
            SP_LOG_WARN(QStringLiteral("Network"), message);
            emit runtimeError(message);
            return;
        }
        kicked_ = true;
        // 管理员踢出：只重连控制通道，不自动 Join/Resume 回房（文件通道保持下载）。
        // 用 OutsideWaiting 避免 30 秒切换看门狗回滚成自动找房。
        reconnectJoin_ = false;
        roomSwitchPhase_ = RoomSwitchPhase::OutsideWaiting;
        roomSwitchPhaseSinceUs_ = steadyNowUs();
        const QString message =
            QStringLiteral("已被服务端移出房间，已交由服务端自动寻找有空位的房间");
        lastError_ = message.toStdString();
        SP_LOG_WARN(QStringLiteral("Network"), message);
        emit runtimeError(message);
    });
    // 灯光库明细（只读）：收到即替换本地缓存并通知界面刷新。
    controller_.setLightingLibraryHandler([this](const protocol::LightingLibrary& library) {
        lightingLibraryEntries_ = library.entries;
        emit lightingStateChanged();
    });
    pumpTimer_.setInterval(config_.pumpIntervalMs > 0 ? config_.pumpIntervalMs : 10);
    QObject::connect(&pumpTimer_, &QTimer::timeout, this, &PlayerRuntime::tick);

    reconnectTimer_.setSingleShot(true);
    reconnectTimer_.setInterval(3000);
    QObject::connect(&reconnectTimer_, &QTimer::timeout, this, [this] {
        if (!running_) {
            return;
        }
        // 断线重连的节拍由计时器自身维持：连接被立即拒绝时，客户端状态可能在同一个
        // 轮询周期内从 Closed 回到 Closed，不产生状态变更回调，若只在回调里重启计时器，
        // 重连就会停摆（表现为界面长期停在“已断开”）。
        const sdk::ClientState state = controller_.client().state();
        if (state == sdk::ClientState::Closed || state == sdk::ClientState::Idle) {
            SP_LOG_INFO(QStringLiteral("Network"),
                        kicked_ ? QStringLiteral("正在重新连接服务器（已被移出房间，不会自动回房）…")
                                : QStringLiteral("正在重新连接服务器…"));
            // 被踢/切房后 token 已被清空：需要进房时按全新 Join，房间外等待时只建链。
            // 本地文件未下载完时同样只建链：进房前必须完成启动文件检查。
            if (reconnectJoin_ && materialCheckDone_) {
                roomSwitchPhase_ = RoomSwitchPhase::Joining;
                roomSwitchPhaseSinceUs_ = steadyNowUs();
                controller_.connect(true);
            } else {
                controller_.connect(false);
            }
        }
        armReconnect();
    });

    // 200ms 聚合哈希结果后发一次批量清单；3 秒无回执按“全部需要上传”处理。
    uploadPlanTimer_.setSingleShot(true);
    uploadPlanTimer_.setInterval(200);
    QObject::connect(&uploadPlanTimer_, &QTimer::timeout, this,
                     [this] { flushUploadPlan(); });
    uploadPlanTimeout_.setSingleShot(true);
    QObject::connect(&uploadPlanTimeout_, &QTimer::timeout, this,
                     [this] { releaseUploadPlan(true); });
}

PlayerRuntime::~PlayerRuntime()
{
    destroyLighting();
    pumpTimer_.stop();
    if (timecodeOutputs_) {
        timecodeOutputs_->stop();
        timecodeOutputs_.reset();
    }

    controller_.client().abort();
    stopHashPool();
    if (usbCopyThread_.joinable()) {
        usbCopyThread_.join();
    }
    if (importCopyThread_.joinable()) {
        importCopyThread_.join();
    }
}

bool PlayerRuntime::start()
{
    if (running_) {
        return true;
    }
    kicked_ = false;

    // 起始状态：进房前先检查本地文件（全局素材，不依赖房间）。
    startupPhase_ = StartupPhase::FileCheck;
    materialCheckRetryAtUs_ = 0;
    materialCheckStatusAtUs_ = 0;
    progressSampleAtUs_ = 0;
    progressSampleBytes_ = 0;
    downloadBytesPerSec_ = 0.0;
    materialCheckDone_ = localLibraryComplete();
    controller_.setAdmissionOpen(materialCheckDone_);

    // 素材由独立 sp_fileserver 同步到本地目录；本地齐全后才进房。
    fileChannelReady_ = true;

    if (materialCheckDone_) {
        // 本地素材齐全：直接进房。
        startupPhase_ = StartupPhase::InRoom;
        if (!controller_.connect()) {
        
            lastError_ = "client connect failed";
            SP_LOG_ERROR(QStringLiteral("Network"),
                         QStringLiteral("连接服务器失败：%1:%2")
                             .arg(QString::fromStdString(config_.serverHost))
                             .arg(config_.serverPort));
            emit runtimeError(QString::fromStdString(lastError_));
            return false;
        }
        SP_LOG_INFO(QStringLiteral("Material"),
                    QStringLiteral("启动检查：本地素材齐全，直接进房"));
        emit materialLibraryStatus(QStringLiteral("启动检查：本地素材齐全，直接进房"));
    } else {
        // 本地素材不完整：先同步，全部就绪后再进房（由 pumpMaterialStartupCheck 发起连接）。
        startupPhase_ = StartupPhase::FileSync;
        if (materials_.manifest().materials.empty()) {
            SP_LOG_INFO(QStringLiteral("Material"),
                        QStringLiteral("启动检查：本地没有素材文件，先同步素材库"));
            emit materialLibraryStatus(
                QStringLiteral("本地没有素材文件，正在同步素材库，完成后进房"));
        } else {
            SP_LOG_INFO(QStringLiteral("Material"),
                        QStringLiteral("启动检查：本地素材不完整，先同步文件，完成后再进房"));
            emit materialLibraryStatus(
                QStringLiteral("启动检查：本地素材不完整，正在同步文件，完成后进房"));
        }
    }

    running_ = true;
    lastClockSyncUs_ = 0;
    pumpTimer_.start();
    if (materialCheckDone_) {
        SP_LOG_INFO(QStringLiteral("Network"),
                    QStringLiteral("已发起连接：%1:%2%3（房间 %4，角色 %5）")
                        .arg(QString::fromStdString(config_.serverHost))
                        .arg(config_.serverPort)
                        .arg(config_.serverBackupPort != 0
                                 ? QStringLiteral("（备用 %1）").arg(config_.serverBackupPort)
                                 : QString())
                        .arg(config_.client.roomId)
                        .arg(config_.client.role == protocol::Role::Host
                                 ? QStringLiteral("主播")
                                 : QStringLiteral("分播")));
    } else {
        SP_LOG_INFO(QStringLiteral("Network"),
                    QStringLiteral("素材同步完成前不进房：文件通道已连接 %1:%2")
                        .arg(QString::fromStdString(config_.serverHost))
                        .arg(config_.filePort));
    }
    if (config_.timecode.enabled || !config_.timecode.outputs.empty()) {
        auto hub = std::make_unique<TimecodeOutputHub>();
        // 默认只走信号槽主路径；UDP/MIDI 必须显式配置开启。
        std::vector<std::string> outputs = config_.timecode.outputs;
        if (outputs.empty()) {
            outputs.push_back("slot");
        }
        const bool host = config_.client.role == protocol::Role::Host;
        for (const std::string& name : outputs) {
            if (name == "udp") {
                hub->add(std::make_unique<UdpTimecodeOutput>(config_.timecode.ip,
                                                             config_.timecode.port));
            } else if (name == "slot") {
                hub->add(std::make_unique<SlotTimecodeOutput>(
                    [this](const TimecodeSample& sample) {
                        emit timecodeSample(sample.frameRate, sample.ptsUs, sample.wallMs,
                                            sample.seq, QString::fromStdString(sample.role));
                    }));
            } else if (name == "midi") {
                hub->add(std::make_unique<MidiTimecodeOutput>(config_.timecode.midiDevice));
            } else {
                SP_LOG_WARN(QStringLiteral("Timecode"),
                            QStringLiteral("未知时间码输出已忽略：%1")
                                .arg(QString::fromStdString(name)));
            }
        }
        std::vector<std::string> errors;
        hub->start(host ? "host" : "replica", &errors);
        if (std::find(outputs.begin(), outputs.end(), "midi") != outputs.end()) {
            // 端口号是 enumerate 下标：把可用端口清单打出来，便于在 ini 里选择。
            const QStringList ports = MtcMidiOutput::deviceNames();
            SP_LOG_INFO(QStringLiteral("Timecode"),
                        ports.isEmpty()
                            ? QStringLiteral("MIDI 输出端口（端口号 %1）：未发现可用设备")
                                  .arg(config_.timecode.midiDevice)
                            : QStringLiteral("MIDI 输出端口（当前端口号 %1）：%2")
                                  .arg(config_.timecode.midiDevice)
                                  .arg(ports.join(QStringLiteral(", "))));
        }
        for (const std::string& error : errors) {
            SP_LOG_ERROR(QStringLiteral("Timecode"),
                         QStringLiteral("时间码输出未启动：%1")
                             .arg(QString::fromStdString(error)));
        }
        if (!errors.empty()) {
            SP_LOG_INFO(QStringLiteral("Timecode"),
                        QStringLiteral("其余时间码输出继续运行（角色 %1）")
                            .arg(host ? QStringLiteral("host") : QStringLiteral("replica")));
        }
        timecodeOutputs_ = std::move(hub);
    }
    return true;
}

void PlayerRuntime::stop()
{
    if (timecodeOutputs_) {
        timecodeOutputs_->stop();
    }
    if (!running_) {
        return;
    }
    running_ = false;
    pumpTimer_.stop();
    reconnectTimer_.stop();

    controller_.disconnect();
    SP_LOG_INFO(QStringLiteral("Network"), QStringLiteral("客户端已停止"));
}

protocol::RoomId PlayerRuntime::activeRoomId() const noexcept
{
    return joinedRoomId_;
}

bool PlayerRuntime::isRoomSwitchInProgress() const
{
    return roomSwitchPhase_ == RoomSwitchPhase::Leaving ||
        roomSwitchPhase_ == RoomSwitchPhase::WaitingReconnect ||
        roomSwitchPhase_ == RoomSwitchPhase::Joining;
}

bool PlayerRuntime::isWaitingOutsideRoom() const
{
    return roomSwitchPhase_ == RoomSwitchPhase::OutsideWaiting ||
        roomSwitchPhase_ == RoomSwitchPhase::Failed;
}

bool PlayerRuntime::canSwitchRoom(QString* reason) const
{
    const auto fail = [reason](const QString& text) {
        if (reason != nullptr) {
            *reason = text;
        }
        return false;
    };
    if (!running_) {
        return fail(QStringLiteral("客户端尚未启动"));
    }
    if (isRoomSwitchInProgress()) {
        return fail(QStringLiteral("正在切换房间，请稍候"));
    }
    if (!isJoined()) {
        // 房间外等待：允许手动选择目标房。
        return true;
    }
    const bool host = config().client.role == protocol::Role::Host;
    const bool syncLock = controller_.syncStrictness() != 0;
    if (!syncLock && host) {
        // Follow：主播不允许切换房间；Sync-Lock 主播保持原能力。
        return fail(QStringLiteral("Follow 模式主播不允许切换房间"));
    }
    const protocol::Phase phase = controller_.phase();
    // 暂停也算播放中：暂停中同样禁止切房；Sync-Lock 额外把收尾中也算在禁切。
    const bool blockedPhase =
        phase == protocol::Phase::Preparing || phase == protocol::Phase::Scheduled ||
        phase == protocol::Phase::Playing || phase == protocol::Phase::Paused ||
        (syncLock && phase == protocol::Phase::Stopping);
    const QString phaseText = [phase]() {
        switch (phase) {
        case protocol::Phase::Preparing:
            return QStringLiteral("准备中");
        case protocol::Phase::Scheduled:
            return QStringLiteral("已排期");
        case protocol::Phase::Playing:
            return QStringLiteral("正在播");
        case protocol::Phase::Paused:
            return QStringLiteral("已暂停");
        case protocol::Phase::Stopping:
            return QStringLiteral("收尾中");
        default:
            return QString();
        }
    }();
    if (blockedPhase) {
        return fail(QStringLiteral("当前%1，请等所有播放结束后再切换房间").arg(phaseText));
    }
    const sdk::PlayerPortState state = adapter_.status().state;
    if (state == sdk::PlayerPortState::Preparing ||
        state == sdk::PlayerPortState::Playing) {
        return fail(QStringLiteral("本地播放尚未结束，请等播放结束后再切换房间"));
    }
    return true;
}

void PlayerRuntime::setRoomId(protocol::RoomId roomId)
{
    (void)requestRoomSwitch(roomId);
}

bool PlayerRuntime::requestRoomSwitch(protocol::RoomId roomId)
{
    if (!kRoomSwitchEnabled && isJoined()) {
        // 切房总开关关闭：已在房间内时任何入口都不再发起切房，房间保持不变。
        const QString text = QStringLiteral("房间切换暂未开放");
        lastError_ = text.toStdString();
        emit runtimeError(text);
        return false;
    }
    QString reason;
    if (!canSwitchRoom(&reason)) {
        lastError_ = reason.toStdString();
        SP_LOG_WARN(QStringLiteral("Network"), reason);
        emit runtimeError(reason);
        return false;
    }
    if (!running_) {
        return false;
    }
    if (isJoined() && roomId == joinedRoomId_) {
        const QString message = roomId == protocol::kAutoRoomId
            ? QStringLiteral("已在自动分配的房间中")
            : QStringLiteral("已经在房间 %1 中").arg(roomId);
        lastError_ = message.toStdString();
        emit runtimeError(message);
        return false;
    }

    if (!isJoined()) {
        // 房间外（首次启动/被移出/失败）：没有旧房可离开，直接按目标 Join。
        switchSourceRoomId_ = 0;
        switchTargetRoomId_ = roomId;
        roomSwitchTrigger_ = RoomSwitchTrigger::User;
        roomSwitchRollbackStage_ = 0;
        reconnectJoin_ = true;
        joinedRoomId_ = 0;
        kicked_ = false;
        config_.client.roomId = roomId;
        controller_.client().setRoomId(roomId);
        roomSwitchPhaseSinceUs_ = steadyNowUs();
        const sdk::ClientState state = controller_.client().state();
        if (state == sdk::ClientState::Connected) {
            if (!controller_.joinNow()) {
                roomSwitchPhase_ = RoomSwitchPhase::Failed;
                emit roomSwitchStateChanged();
                return false;
            }
            roomSwitchPhase_ = RoomSwitchPhase::Joining;
        } else if (state == sdk::ClientState::Closed || state == sdk::ClientState::Idle) {
            roomSwitchPhase_ = RoomSwitchPhase::WaitingReconnect;
            armReconnect();
        } else {
            controller_.client().abort();
            roomSwitchPhase_ = RoomSwitchPhase::WaitingReconnect;
            armReconnect();
        }
        const QString roomText = roomId == protocol::kAutoRoomId
            ? QStringLiteral("自动分配")
            : QString::number(roomId);
        SP_LOG_INFO(QStringLiteral("Network"),
                    QStringLiteral("房间外等待，正在进入房间 %1").arg(roomText));
        emit roomSwitchStateChanged();
        return true;
    }

    beginRoomLeave(RoomSwitchTrigger::User, roomId);
    return true;
}

void PlayerRuntime::beginRoomLeave(RoomSwitchTrigger trigger,
                                   protocol::RoomId targetRoomId)
{
    switchSourceRoomId_ = joinedRoomId_ != 0 ? joinedRoomId_ : config_.client.roomId;
    switchTargetRoomId_ = targetRoomId;
    roomSwitchTrigger_ = trigger;
    roomSwitchRollbackStage_ = 0;
    // 主播离开被移出后不自动回房；其余入口重连后自动 Join。
    reconnectJoin_ = trigger != RoomSwitchTrigger::HostLeft;
    roomSwitchPhase_ = RoomSwitchPhase::Leaving;
    roomSwitchPhaseSinceUs_ = steadyNowUs();
    kicked_ = false;

    const QString sourceText = switchSourceRoomId_ == protocol::kAutoRoomId
        ? QStringLiteral("自动分配的房间")
        : QStringLiteral("房间 %1").arg(switchSourceRoomId_);
    const QString targetText = targetRoomId == protocol::kAutoRoomId
        ? QStringLiteral("自动分配")
        : QString::number(targetRoomId);
    SP_LOG_INFO(QStringLiteral("Network"),
                QStringLiteral("离开%1，目标房间 %2").arg(sourceText, targetText));

    // B1：先用旧房号 + 旧 token 正常离开，再改动任何房号/令牌。
    if (trigger == RoomSwitchTrigger::User) {
        controller_.disconnect();
    }

    // 统一离开清理：停本轮、关文件通道（本地镜像保留，新房间重新全量同步）。

    controller_.onDisconnected(true);
    emit roomSwitchStateChanged();

    const sdk::ClientState state = controller_.client().state();
    if (state == sdk::ClientState::Closed || state == sdk::ClientState::Idle ||
        (trigger != RoomSwitchTrigger::User && state != sdk::ClientState::Closing)) {
        enterAfterLeave();
    }
}

void PlayerRuntime::enterAfterLeave()
{
    if (roomSwitchPhase_ != RoomSwitchPhase::Leaving) {
        return;
    }
    // Leave 已落定，提交目标房号并清空旧 token/sessionId。
    config_.client.roomId = switchTargetRoomId_;
    controller_.client().setRoomId(switchTargetRoomId_);
    joinedRoomId_ = 0;
    resetHostSnapshotState();
    roomSwitchPhaseSinceUs_ = steadyNowUs();
    roomSwitchPhase_ = reconnectJoin_ ? RoomSwitchPhase::WaitingReconnect
                                      : RoomSwitchPhase::OutsideWaiting;
    emit roomSwitchStateChanged();
    armReconnect();
}

void PlayerRuntime::enterOutsideWaiting(const QString& reasonText)
{

    controller_.onDisconnected(true);
    joinedRoomId_ = 0;
    resetHostSnapshotState();
    roomSwitchTrigger_ = RoomSwitchTrigger::HostLeft;
    reconnectJoin_ = false;
    kicked_ = false;
    roomSwitchPhase_ = RoomSwitchPhase::OutsideWaiting;
    roomSwitchPhaseSinceUs_ = steadyNowUs();
    roomSwitchRollbackStage_ = 0;
    lastError_ = reasonText.toStdString();
    SP_LOG_WARN(QStringLiteral("Network"), reasonText);
    emit runtimeError(reasonText);
    emit roomSwitchStateChanged();
    armReconnect();
}

void PlayerRuntime::beginRoomSwitchRollback()
{
    // 切房失败不退出：按固定 3 秒轮询任意有空位的房间，直到成功。
    roomSwitchRollbackStage_ = 2;
    switchTargetRoomId_ = protocol::kAutoRoomId;
    reconnectJoin_ = true;
    kicked_ = false;
    config_.client.roomId = protocol::kAutoRoomId;
    controller_.client().setRoomId(protocol::kAutoRoomId);
    joinedRoomId_ = 0;
    resetHostSnapshotState();
    roomSwitchPhase_ = RoomSwitchPhase::WaitingReconnect;
    roomSwitchPhaseSinceUs_ = steadyNowUs();
    const QString message =
        QStringLiteral("目标房间不可用，3 秒后自动寻找有空位的房间");
    lastError_ = message.toStdString();
    SP_LOG_WARN(QStringLiteral("Network"), message);
    emit runtimeError(message);
    emit roomSwitchStateChanged();
    armReconnect();
}

void PlayerRuntime::markRoomJoined(protocol::RoomId roomId)
{
    const bool changed = joinedRoomId_ != roomId;
    const bool persistTarget = roomSwitchTrigger_ == RoomSwitchTrigger::User &&
        switchTargetRoomId_ != protocol::kAutoRoomId;
    joinedRoomId_ = roomId;
    config_.client.roomId = roomId;
    // 仅用户显式选定的房间在成功进房后落盘；自动分配/被踢回房不改写 ini。
    if (changed && persistTarget) {
        persistRoomId(roomId);
    }
    if (roomSwitchPhase_ != RoomSwitchPhase::None) {
        roomSwitchPhase_ = RoomSwitchPhase::None;
        roomSwitchTrigger_ = RoomSwitchTrigger::User;
        roomSwitchRollbackStage_ = 0;
    }
    reconnectJoin_ = true;
    kicked_ = false;
    emit roomSwitchStateChanged();
}

void PlayerRuntime::persistRoomId(protocol::RoomId roomId)
{
    const QString configPath = QCoreApplication::instance() == nullptr
        ? QString()
        : QCoreApplication::instance()->property("syncplayer.configPath").toString();
    if (configPath.isEmpty()) {
        QSettings settings;
        settings.setValue(QStringLiteral("player/roomId"),
                          QVariant::fromValue<qulonglong>(roomId));
    } else {
        QSettings settings(configPath, QSettings::IniFormat);
        settings.setValue(QStringLiteral("player/roomId"),
                          QVariant::fromValue<qulonglong>(roomId));
    }
}

bool PlayerRuntime::rejoinRoom()
{
    if (!running_ || isJoined() || isRoomSwitchInProgress()) {
        return false;
    }
    const protocol::RoomId target =
        joinedRoomId_ != 0 ? joinedRoomId_ : config_.client.roomId;
    return requestRoomSwitch(target == 0 ? protocol::kAutoRoomId : target);
}

bool PlayerRuntime::setMuted(bool muted, bool publishToRoom)
{
    muted_ = muted;
    const bool applied = adapter_.setMuted(muted);
    reportPortVolume(false);
    // 主播在界面上操作：本地已生效，再把状态作为 HostCommand 同步给分播。
    if (publishToRoom) {
        controller_.setMuted(muted);
    }
    return applied;
}

bool PlayerRuntime::setVolume(int percent, bool publishToRoom)
{
    volume_ = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
    const bool applied = adapter_.setVolume(static_cast<std::uint8_t>(volume_));
    reportPortVolume(false);
    if (publishToRoom) {
        controller_.setVolume(volume_);
    }
    return applied;
}

bool PlayerRuntime::playLocalFile(const QString& path, QString& error,
                                  protocol::PositionUs positionUs)
{
    adapter_.stop();
    std::string materialPath = nativePath(path);
    if (!adapter_.prepare(materialPath, positionUs)) {
        error = QString::fromStdString(adapter_.lastError());
        return false;
    }
    if (!adapter_.start(positionUs, steadyNowUs())) {
        error = QString::fromStdString(adapter_.lastError());
        return false;
    }
    return true;
}

bool PlayerRuntime::pauseLocalPlayback()
{
    return adapter_.pause();
}

bool PlayerRuntime::resumeLocalPlayback()
{
    return adapter_.resume();
}

bool PlayerRuntime::seekTo(protocol::PositionUs positionUs)
{
    return controller_.seekTo(positionUs);
}

bool PlayerRuntime::setPlaybackRate(double rate)
{
    return controller_.setRate(rate);
}

bool PlayerRuntime::stepFrameForward()
{
    return controller_.stepFrameForward();
}

bool PlayerRuntime::stepFrameBackward()
{
    return controller_.stepFrameBackward();
}

void PlayerRuntime::reportPortVolume(bool force)
{
    sdk::PlayerClient& client = controller_.client();
    // 服务端未声明 v5.1 能力时不发新消息，避免旧服务端按协议错误断开连接。
    if (!client.isReady() ||
        client.peerVersionMinor() < protocol::kPortVolumeMinMinor) {
        return;
    }
    const auto volume = static_cast<std::uint8_t>(volume_);
    if (!force && portVolumeReported_ && volume == lastPortVolume_ &&
        muted_ == lastPortMuted_) {
        return;
    }
    if (client.sendPortVolumeReport(volume, muted_)) {
        portVolumeReported_ = true;
        lastPortVolume_ = volume;
        lastPortMuted_ = muted_;
    }
}

sdk::PlayerPortState PlayerRuntime::playerPortState() const
{
    return adapter_.status().state;
}

void PlayerRuntime::setVideoOutputSize(const QSize& size)
{
    engine_.setVideoOutputSize(size);
}

void PlayerRuntime::setGpuRendering(bool enabled)
{
    engine_.setGpuOutputEnabled(enabled);
}

void PlayerRuntime::setPresentedSignature(const QString& signature, double ptsSeconds)
{
    if (MediaContainer* media = mediaPlayer()) {
        media->setPresentedSignature(signature, ptsSeconds);
    }
}

QImage PlayerRuntime::sourceSnapshotImage()
{
    return engine_.sourceFrameImage();
}

void PlayerRuntime::saveSnapshotAsync(const QString& path)
{
    // 取当前已呈现帧的源帧引用（引用计数保证工作线程转换期间像素不被解码端复用）。
    MediaContainer* player = engine_.mediaPlayer();
    const VideoFrame last = player != nullptr ? player->lastFrame() : VideoFrame();
    QPointer<PlayerRuntime> guard(this);
    std::thread([guard, last, path] {
        QElapsedTimer timer;
        timer.start();
        QImage snapshot = FFmpegDecoder::sourceFrameToImage(last.sourceFrame);
        if (snapshot.isNull()) {
            snapshot = last.image;
        }
        const bool ok = !snapshot.isNull() && snapshot.save(path, "PNG");
        const QSize size = snapshot.size();
        const qint64 elapsedMs = timer.elapsed();
        if (guard == nullptr) {
            return;
        }
        QMetaObject::invokeMethod(guard.data(), [guard, ok, path, size, elapsedMs] {
            if (guard == nullptr) {
                return;
            }
            if (ok) {
                SP_LOG_INFO(QStringLiteral("Ui"),
                            QStringLiteral("保存快照：%1（%2x%3，耗时 %4 ms）")
                                .arg(path)
                                .arg(size.width())
                                .arg(size.height())
                                .arg(elapsedMs));
            } else {
                SP_LOG_WARN(QStringLiteral("Ui"),
                            QStringLiteral("保存快照失败：%1").arg(path));
            }
            emit guard->snapshotSaved(ok, path, size);
        }, Qt::QueuedConnection);
    }).detach();
}

bool PlayerRuntime::sendHostMaterial(const QString& path, QString& error)
{
    return sendHostMaterials(QStringList{path}, error);
}

bool PlayerRuntime::copyMaterialsToLocalFolder(const QStringList& inputs, QString& error)
{
    (void)inputs;
    error = QStringLiteral("素材上传已取消，请通过管理端或设备 Web 上传");
    return false;
    if (config_.client.role != protocol::Role::Host) {
        error = QStringLiteral("仅主播端可导入素材");
        return false;
    }
    if (importCopyRunning_) {
        error = QStringLiteral("已有素材正在导入");
        return false;
    }
    const QString directory = utf8(config_.material.sourceDirectory);
    if (directory.isEmpty()) {
        error = QStringLiteral("未配置本地素材目录");
        return false;
    }
    const QStringList paths = expandMaterialInputs(inputs);
    if (paths.isEmpty()) {
        error = QStringLiteral("未找到可导入的素材文件");
        return false;
    }
    if (!QDir().mkpath(directory)) {
        error = QStringLiteral("无法创建本地素材目录");
        return false;
    }
    if (!materialFolderPrimed_) {
        scanMaterialFolder(true);
    }

    if (importCopyThread_.joinable()) {
        importCopyThread_.join();
    }
    importCopyRunning_ = true;
    emit materialUploadState(QStringLiteral("正在导入 %1 个素材…").arg(paths.size()));
    // 大文件复制放到工作线程：同步 QFile::copy 会把界面线程卡住数秒，播放随之卡顿。
    importCopyThread_ = std::thread([this, directory, paths] {
        QStringList copied;
        QStringList failed;
        for (const QString& path : paths) {
            const QFileInfo info(path);
            const QString target = QDir(directory).filePath(info.fileName());
            if (QFileInfo(target).absoluteFilePath() == info.absoluteFilePath()) {
                continue;
            }
            const QFileInfo existing(target);
            if (existing.exists()) {
                if (existing.size() == info.size()) {
                    continue;
                }
                failed.push_back(info.fileName());
                continue;
            }
            if (QFile::copy(info.absoluteFilePath(), target)) {
                copied.push_back(target);
            } else {
                failed.push_back(info.fileName());
            }
        }
        QMetaObject::invokeMethod(
            this,
            [this, copied, failed] {
                importCopyRunning_ = false;
                if (copied.isEmpty()) {
                    const QString message = failed.isEmpty()
                        ? QStringLiteral("没有新增素材")
                        : QStringLiteral("素材导入失败：%1").arg(failed.join(QStringLiteral("、")));
                    SP_LOG_WARN(QStringLiteral("Material"), message);
                    emit materialImportFinished(false, message);
                    return;
                }
                // 复制完成后立即扫描：新增文件自动进入同步队列。
                scanMaterialFolder(false);
                QString message = QStringLiteral("已导入 %1 个素材").arg(copied.size());
                if (!failed.isEmpty()) {
                    message += QStringLiteral("，%1 个失败（同名不同大小）").arg(failed.size());
                    SP_LOG_WARN(QStringLiteral("Material"),
                                QStringLiteral("素材复制失败：%1")
                                    .arg(failed.join(QStringLiteral("、"))));
                }
                SP_LOG_INFO(QStringLiteral("Material"), message);
                emit materialImportFinished(true, message);
            },
            Qt::QueuedConnection);
    });
    error.clear();
    return true;
}

void PlayerRuntime::scanMaterialFolder(bool primeOnly)
{
    const QString directory = utf8(config_.material.sourceDirectory);
    if (directory.isEmpty()) {
        return;
    }
    std::map<QString, qint64> current;
    const QFileInfoList entries =
        QDir(directory).entryInfoList(QDir::Files | QDir::NoSymLinks);
    for (const QFileInfo& info : entries) {
        if (isMediaFile(info.fileName())) {
            current[info.absoluteFilePath()] = info.size();
        }
    }

    if (primeOnly || !materialFolderPrimed_) {
        materialFolderSnapshot_ = std::move(current);
        materialFolderPrimed_ = true;
        return;
    }

    QStringList added;
    for (const auto& item : current) {
        if (materialFolderSnapshot_.find(item.first) == materialFolderSnapshot_.end()) {
            added.push_back(item.first);
        }
    }
    QStringList removedNames;
    for (const auto& item : materialFolderSnapshot_) {
        if (current.find(item.first) == current.end()) {
            removedNames.push_back(QFileInfo(item.first).fileName());
        }
    }
    materialFolderSnapshot_ = std::move(current);

    if (!added.isEmpty()) {
        QString uploadError;
        if (!sendHostMaterials(added, uploadError)) {
            SP_LOG_WARN(QStringLiteral("Material"),
                        QStringLiteral("本地素材目录新增素材入队失败：%1").arg(uploadError));
        } else {
            SP_LOG_INFO(QStringLiteral("Material"),
                        QStringLiteral("本地素材目录新增 %1 个素材，已加入同步")
                            .arg(added.size()));
        }
    }

    // 本地目录里被删掉的素材，同步从服务器素材库下架。
    for (const QString& name : removedNames) {
        for (const fileserver::MaterialView& view : materials_.materials()) {
            if (utf8(view.entry.materialId) == name) {
                SP_LOG_INFO(QStringLiteral("Material"),
                            QStringLiteral("本地素材已删除，同步下架：%1").arg(name));
                (void)materials_.deleteMaterial(view.entry.sha256);
                break;
            }
        }
    }
}

bool PlayerRuntime::sendHostMaterials(const QStringList& inputs, QString& error)
{
    (void)inputs;
    error = QStringLiteral("素材上传已取消，请通过管理端或设备 Web 上传");
    return false;
    if (config_.client.role != protocol::Role::Host) {
        error = QStringLiteral("仅主播端可上传素材");
        return false;
    }
    const QStringList paths = expandMaterialInputs(inputs);
    if (paths.isEmpty()) {
        error = QStringLiteral("未找到可上传的素材文件");
        return false;
    }

    // 只把路径排进固定线程池，线程数不随素材数量增长。
    ensureHashPool();
    {
        std::lock_guard<std::mutex> lock(hashMutex_);
        for (const QString& path : paths) {
            hashJobs_.push_back(UploadHashJob{path, uploadGeneration_});
        }
    }
    hashCv_.notify_all();
    uploadHashOutstanding_ += paths.size();
    uploadBatchTotal_ += paths.size();
    SP_LOG_INFO(QStringLiteral("Material"),
                QStringLiteral("加入上传队列：%1 个素材").arg(paths.size()));
    emit materialUploadState(QStringLiteral("已加入上传队列：%1 个素材").arg(paths.size()));
    error.clear();
    return true;
}

void PlayerRuntime::hashUploadFile(const UploadHashJob& job)
{
    const QString absolute = QFileInfo(job.path).absoluteFilePath();
    std::string hash;
    std::uint64_t sizeBytes = 0;
    const bool ok =
        sdk::sha256File(nativePath(absolute), hash, sizeBytes) && sizeBytes > 0;
    QMetaObject::invokeMethod(
        this,
        [this, path = job.path, hash, sizeBytes, ok, generation = job.generation] {
            onUploadHashed(path, hash, sizeBytes, ok, generation);
        },
        Qt::QueuedConnection);
}

void PlayerRuntime::ensureHashPool()
{
    if (!hashWorkers_.empty()) {
        return;
    }
    hashPoolStop_ = false;
    const unsigned hardware = std::thread::hardware_concurrency();
    const std::size_t count = std::max<std::size_t>(1, hardware == 0 ? 2 : hardware);
    hashWorkers_.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        hashWorkers_.emplace_back([this] { hashWorkerLoop(); });
    }
}

void PlayerRuntime::stopHashPool()
{
    {
        std::lock_guard<std::mutex> lock(hashMutex_);
        hashPoolStop_ = true;
        hashJobs_.clear();
    }
    hashCv_.notify_all();
    for (std::thread& worker : hashWorkers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    hashWorkers_.clear();
}

void PlayerRuntime::hashWorkerLoop()
{
    for (;;) {
        UploadHashJob job;
        {
            std::unique_lock<std::mutex> lock(hashMutex_);
            hashCv_.wait(lock, [this] { return hashPoolStop_ || !hashJobs_.empty(); });
            if (hashPoolStop_ && hashJobs_.empty()) {
                return;
            }
            job = std::move(hashJobs_.front());
            hashJobs_.pop_front();
        }
        hashUploadFile(job);
    }
}

void PlayerRuntime::onUploadHashed(const QString& path,
                                   const std::string& sha256,
                                   std::uint64_t sizeBytes,
                                   bool hashOk,
                                   int generation)
{
    if (generation != uploadGeneration_) {
        return;
    }
    if (uploadHashOutstanding_ > 0) {
        --uploadHashOutstanding_;
    }
    const QFileInfo info(path);
    const QString name = info.fileName();
    if (!hashOk) {
        ++uploadBatchFinished_;
        SP_LOG_ERROR(QStringLiteral("Material"),
                     QStringLiteral("素材校验失败：%1").arg(name));
        emit materialUploadState(QStringLiteral("素材校验失败  %1").arg(name));
        pumpHostUploads();
        return;
    }

    const QString hashText = QString::fromStdString(sha256).toLower();
    // 上传前按内容哈希查重：服务器素材库已有同一素材就不再上传。
    for (const fileserver::MaterialView& view : materials_.materials()) {
        if (hashText.compare(utf8(view.entry.sha256), Qt::CaseInsensitive) == 0) {
            ++uploadBatchFinished_;
            SP_LOG_INFO(QStringLiteral("Material"),
                        QStringLiteral("素材已存在，跳过上传：%1（库内：%2）")
                            .arg(name, utf8(view.entry.materialId)));
            emit materialUploadState(
                QStringLiteral("素材已存在，已跳过：%1").arg(utf8(view.entry.materialId)));
            pumpHostUploads();
            return;
        }
    }

    const std::string hash = hashText.toStdString();
    // 同一批里重复选择同一文件（同内容）只上传一次。
    const bool duplicated =
        uploadInFlight_.find(hash) != uploadInFlight_.end() ||
        uploadPlanned_.find(hash) != uploadPlanned_.end() ||
        std::any_of(uploadReady_.begin(), uploadReady_.end(),
                    [&hash](const UploadCandidate& queued) { return queued.hash == hash; });
    if (duplicated) {
        ++uploadBatchFinished_;
        SP_LOG_INFO(QStringLiteral("Material"),
                    QStringLiteral("同一素材已在上传队列，跳过重复：%1").arg(name));
        pumpHostUploads();
        return;
    }

    queueUploadCandidate(UploadCandidate{info.absoluteFilePath(), name, hash, sizeBytes});
}

void PlayerRuntime::queueUploadCandidate(const UploadCandidate& candidate)
{
    uploadPlanned_.emplace(candidate.hash, candidate);
    if (!uploadPlanTimer_.isActive()) {
        uploadPlanTimer_.start();
    }
}

void PlayerRuntime::flushUploadPlan()
{
    if (planPending_ || uploadPlanned_.empty()) {
        return;
    }
    if (!fileChannelReady_ || config_.client.role != protocol::Role::Host) {
        return;
    }
    std::vector<protocol::MaterialBatchItem> entries;
    entries.reserve(std::min<std::size_t>(uploadPlanned_.size(),
                                          protocol::kMaterialBatchEntries));
    planRequestHashes_.clear();
    for (auto it = uploadPlanned_.begin();
         it != uploadPlanned_.end() && entries.size() < protocol::kMaterialBatchEntries; ++it) {
        entries.push_back(protocol::MaterialBatchItem{
            it->second.name.toUtf8().toStdString(), it->first, it->second.sizeBytes});
        planRequestHashes_.push_back(it->first);
    }
    if (!materials_.requestUploadPlan(entries)) {
        // 通道不可用：不做清单核对，直接按需上传。
        releaseUploadPlan(true);
        return;
    }
    planPending_ = true;
    uploadPlanTimeout_.start(3000);
}

void PlayerRuntime::onUploadPlan(const std::vector<std::string>& missingHashes)
{
    if (!planPending_) {
        return;
    }
    planPending_ = false;
    uploadPlanTimeout_.stop();
    std::set<std::string> missing(missingHashes.begin(), missingHashes.end());
    if (missing.size() > planRequestHashes_.size()) {
        // 回执异常：按全部缺失处理，保证不丢素材。
        missing.clear();
        missing.insert(planRequestHashes_.begin(), planRequestHashes_.end());
    }
    for (const std::string& hash : planRequestHashes_) {
        const auto found = uploadPlanned_.find(hash);
        if (found == uploadPlanned_.end()) {
            continue;
        }
        if (missing.find(hash) != missing.end()) {
            uploadReady_.push_back(found->second);
        } else {
            ++uploadBatchFinished_;
            SP_LOG_INFO(QStringLiteral("Material"),
                        QStringLiteral("服务器已有同一内容，跳过上传：%1")
                            .arg(found->second.name));
            emit materialUploadState(
                QStringLiteral("素材已存在，已跳过：%1").arg(found->second.name));
        }
        uploadPlanned_.erase(found);
    }
    planRequestHashes_.clear();
    if (!uploadPlanned_.empty()) {
        flushUploadPlan();
    }
    pumpHostUploads();
}

void PlayerRuntime::releaseUploadPlan(bool uploadAll)
{
    planPending_ = false;
    uploadPlanTimeout_.stop();
    if (uploadAll) {
        for (const std::string& hash : planRequestHashes_) {
            const auto found = uploadPlanned_.find(hash);
            if (found != uploadPlanned_.end()) {
                uploadReady_.push_back(found->second);
                uploadPlanned_.erase(found);
            }
        }
    }
    planRequestHashes_.clear();
    if (!uploadPlanned_.empty()) {
        flushUploadPlan();
    }
    pumpHostUploads();
}

void PlayerRuntime::pumpHostUploads()
{
    if (config_.client.role != protocol::Role::Host) {
        return;
    }
    // 文件通道未就绪时保留队列，onFileChannelState(true) 会再次触发上传。
    if (!fileChannelReady_) {
        return;
    }
    while (!uploadReady_.empty()) {
        const UploadCandidate candidate = uploadReady_.front();
        uploadReady_.pop_front();
        if (uploadInFlight_.find(candidate.hash) != uploadInFlight_.end()) {
            ++uploadBatchFinished_;
            continue;
        }
        const int position =
            uploadBatchFinished_ + static_cast<int>(uploadInFlight_.size()) + 1;
        std::string error;
        if (!materials_.startUploadWithHash(nativePath(candidate.path),
                                            candidate.name.toUtf8().toStdString(),
                                            candidate.hash, candidate.sizeBytes, error)) {
            ++uploadBatchFinished_;
            SP_LOG_ERROR(QStringLiteral("Material"),
                         QStringLiteral("素材上传失败：%1：%2")
                             .arg(candidate.name, utf8(error)));
            emit materialUploadState(QStringLiteral("素材上传失败  %1").arg(candidate.name));
            continue;
        }
        uploadInFlight_.emplace(candidate.hash, candidate);
        emit materialUploadState(
            QStringLiteral("上传中 [%1/%2]  %3")
                .arg(position)
                .arg(std::max(uploadBatchTotal_, position))
                .arg(candidate.name));
        SP_LOG_INFO(QStringLiteral("Material"),
                    QStringLiteral("开始上传素材：%1（并发 %2）")
                        .arg(candidate.name)
                        .arg(uploadInFlight_.size()));
    }

    if (uploadInFlight_.empty() && uploadReady_.empty() && uploadHashOutstanding_ == 0 &&
        uploadPlanned_.empty() && !planPending_) {
        if (uploadBatchTotal_ > 0) {
            SP_LOG_INFO(QStringLiteral("Material"),
                        QStringLiteral("批量上传结束：共 %1 个素材").arg(uploadBatchTotal_));
            emit materialUploadState(
                QStringLiteral("批量上传结束：共 %1 个素材").arg(uploadBatchTotal_));
        }
        resetUploadBatch();
    }
}

void PlayerRuntime::resetUploadBatch()
{
    uploadBatchTotal_ = 0;
    uploadBatchFinished_ = 0;
}

bool PlayerRuntime::cancelMaterialUpload()
{
    if (!materialUploading()) {
        return false;
    }
    ++uploadGeneration_;
    {
        // 丢弃还没开始算哈希的任务，避免取消后继续占用线程池。
        std::lock_guard<std::mutex> lock(hashMutex_);
        hashJobs_.clear();
    }
    uploadPlanTimer_.stop();
    uploadPlanTimeout_.stop();
    uploadPlanned_.clear();
    planRequestHashes_.clear();
    planPending_ = false;
    uploadHashOutstanding_ = 0;
    uploadReady_.clear();
    QString name;
    if (!uploadInFlight_.empty()) {
        name = uploadInFlight_.begin()->second.name;
        uploadInFlight_.clear();
    }
    if (materials_.materialUploading()) {
        (void)materials_.cancelUpload();
    }
    resetUploadBatch();
    SP_LOG_INFO(QStringLiteral("Material"),
                QStringLiteral("已取消批量上传：%1").arg(name));
    emit materialUploadState(QStringLiteral("已取消上传"));
    return true;
}

bool PlayerRuntime::importUsbMaterials(const QStringList& paths, QString& error)
{
    (void)paths;
    error = QStringLiteral("素材上传已取消，请通过管理端或设备 Web 上传");
    return false;
    if (config_.client.role != protocol::Role::Host) {
        error = QStringLiteral("仅主播端可导入U盘素材");
        return false;
    }
    if (usbImportRunning_) {
        error = QStringLiteral("已有U盘素材正在导入");
        return false;
    }
    QStringList files;
    for (const QString& path : paths) {
        if (QFileInfo(path).isFile()) {
            files.push_back(path);
        }
    }
    if (files.isEmpty()) {
        error = QStringLiteral("U盘 files 目录下没有可导入素材");
        return false;
    }

    const QString targetDir = utf8(config_.material.sourceDirectory);
    if (targetDir.isEmpty()) {
        error = QStringLiteral("未配置本地素材目录");
        return false;
    }
    if (usbCopyThread_.joinable()) {
        usbCopyThread_.join();
    }
    usbImportRunning_ = true;
    emit materialUploadState(
        QStringLiteral("正在复制U盘素材到本地目录：%1 个文件").arg(files.size()));
    if (!QDir().mkpath(targetDir)) {
        usbImportRunning_ = false;
        error = QStringLiteral("无法创建本地素材目录");
        return false;
    }
    // 首次导入先建立本地目录基线，复制完成后的单次同步才能识别新增文件。
    if (!materialFolderPrimed_) {
        scanMaterialFolder(true);
    }

    usbCopyThread_ = std::thread([this, targetDir, files] {
        QStringList copied;
        QStringList failed;
        for (const QString& source : files) {
            const QString target = QDir(targetDir).filePath(QFileInfo(source).fileName());
            const QFileInfo existing(target);
            if (existing.exists()) {
                // 同名同大小视为已导入；同名不同大小不覆盖。
                if (existing.size() == QFileInfo(source).size()) {
                    continue;
                }
                failed.push_back(source);
                continue;
            }
            if (QFile::copy(source, target)) {
                copied.push_back(target);
            } else {
                failed.push_back(source);
            }
        }
        QMetaObject::invokeMethod(
            this,
            [this, copied, failed] {
                usbImportRunning_ = false;
                if (!failed.isEmpty()) {
                    SP_LOG_WARN(QStringLiteral("Material"),
                                QStringLiteral("U盘素材复制失败 %1 个").arg(failed.size()));
                }
                if (copied.isEmpty()) {
                    emit materialUploadState(QStringLiteral("U盘没有新增素材"));
                    return;
                }
                // 仅在本次复制完成后执行一次同步，入库并推送到服务器。
                scanMaterialFolder(false);
                SP_LOG_INFO(QStringLiteral("Material"),
                            QStringLiteral("U盘素材已复制到本地目录：%1 个").arg(copied.size()));
                emit materialUploadState(
                    QStringLiteral("U盘素材已复制：%1 个，正在同步").arg(copied.size()));
            },
            Qt::QueuedConnection);
    });
    error.clear();
    return true;
}

bool PlayerRuntime::deleteMaterial(const std::string& materialHash)
{
    const bool ok = config_.client.role == protocol::Role::Host &&
        materials_.deleteMaterial(materialHash);
    if (ok) {
        SP_LOG_INFO(QStringLiteral("Material"),
                    QStringLiteral("已请求删除素材：%1").arg(utf8(materialHash).left(12)));
    }
    return ok;
}

bool PlayerRuntime::selectMaterial(const std::string& materialHash)
{
    // 起始状态：素材文件未全部就绪前拒绝任何选播请求，避免带缺文件起播。
    if (config_.client.role == protocol::Role::Host && !materialCheckDone_) {
        SP_LOG_WARN(QStringLiteral("Material"),
                    QStringLiteral("启动检查未完成，拒绝起播请求：%1")
                        .arg(utf8(materialHash).left(12)));
        emit materialLibraryStatus(
            QStringLiteral("启动检查未完成：素材尚未全部下载，暂不能起播"));
        return false;
    }
    if (config_.client.role != protocol::Role::Host) {
        return false;
    }
    // 选素材经会话层发给服务端：服务端按房间统一下发 Prepare 给主播/分播。
    const auto views = materials_.materials();
    std::vector<std::string> hashes;
    hashes.reserve(views.size());
    for (const fileserver::MaterialView& view : views) {
        hashes.push_back(view.entry.sha256);
    }
    const int index = sdk::playlistIndexOf(hashes, materialHash);
    const bool ok = controller_.client().sendMaterialSelect(
        materialHash, protocol::kFileKindMaterial,
        index >= 0 ? static_cast<std::uint32_t>(index)
                   : protocol::MaterialSelect::kInvalidPlaylistIndex);
    if (ok) {
        // 记录本轮目标素材：预热失败时 preparedHash 会被清空，跳过逻辑仍需原始哈希。
        autoPlayTargetHash_ = materialHash;
        // 同时记录列表序号，供"打开失败后从下一项继续"使用。
        if (index >= 0) {
            lastIssuedIndex_ = index;
        }
        // 人工/自动选择都已生效，取消残留的续播重试。
        advancePending_ = false;
        advanceRetryAtUs_ = 0;
        advanceAttempts_ = 0;
        SP_LOG_INFO(QStringLiteral("Material"),
                    QStringLiteral("已请求选择播放：%1").arg(materialName(materials_, materialHash)));
    }
    return ok;
}

PlayerRuntime::ManualSwitchDecision PlayerRuntime::manualSwitchDecision() const noexcept
{
    if (config_.client.role != protocol::Role::Host) {
        return ManualSwitchDecision::DeniedByConfig;
    }
    // 没有进行中的轮次就不存在"切换"，直接按普通点选处理。
    if (controller_.phase() == protocol::Phase::Idle) {
        return ManualSwitchDecision::Allowed;
    }
    if (autoPlay_) {
        return ManualSwitchDecision::DeniedAutoPlay;
    }
    if (!config_.manualSwitchEnabled) {
        return ManualSwitchDecision::DeniedByConfig;
    }
    return ManualSwitchDecision::Allowed;
}

bool PlayerRuntime::requestManualSwitch(const std::string& materialHash, QString& reason)
{
    if (materialHash.empty()) {
        reason = QStringLiteral("未选择素材");
        return false;
    }
    switch (manualSwitchDecision()) {
    case ManualSwitchDecision::DeniedAutoPlay:
        reason = QStringLiteral("自动播放模式禁止手动操作，不能切换素材");
        return false;
    case ManualSwitchDecision::DeniedByConfig:
        reason = QStringLiteral("配置已禁止播放中手动切换素材");
        return false;
    case ManualSwitchDecision::Allowed:
        break;
    }
    // R-50：播放中或暂停中禁止换素材；加载中、已排定、轮间都算没起播，允许直接换，
    // 不得先停播再换。非空闲态直接带新指针重新向管家发起换素材。
    const protocol::Phase phase = controller_.phase();
    if (phase == protocol::Phase::Playing || phase == protocol::Phase::Paused) {
        reason = QStringLiteral("播放中/暂停中禁止切换素材");
        return false;
    }
    return selectMaterial(materialHash);
}

bool PlayerRuntime::selectFirstPlaylistItem()
{
    if (config_.client.role != protocol::Role::Host) {
        return false;
    }
    if (!materialCheckDone_) {
        return false;
    }
    const auto views = materials_.materials();
    if (views.empty()) {
        return false;
    }
    autoSelectAttempted_ = true;
    autoSelectHash_ = views.front().entry.sha256;
    return selectMaterial(autoSelectHash_);
}

bool PlayerRuntime::stopPlayback()
{
    suppressAutoAdvance_ = true;
    setAutoPlay(false);
    return controller_.stop();
}

void PlayerRuntime::setLoopMode(int mode)
{
    const int clamped = mode < 0 ? 0 : (mode > 2 ? 2 : mode);
    if (loopMode_ == clamped) {
        return;
    }
    loopMode_ = clamped;
    emit loopModeChanged(clamped);
    // 循环模式属于已提交控制：主播下发命令，服务端记录并转发分播。
    if (config_.client.role == protocol::Role::Host && controller_.client().isReady()) {
        (void)controller_.setPlaylistLoop(static_cast<std::uint8_t>(clamped));
    }
    maybeReportPlaybackSnapshot(adapter_.status(), true);
}

void PlayerRuntime::setSeekEnabled(bool on)
{
    if (config_.seekEnabled == on) {
        return;
    }
    config_.seekEnabled = on;
    SP_LOG_INFO(QStringLiteral("Player"),
                on ? QStringLiteral("本端定位开关已开启") : QStringLiteral("本端定位开关已关闭"));
    emit seekRateCapabilityChanged();
}

void PlayerRuntime::setRateEnabled(bool on)
{
    if (config_.rateEnabled == on) {
        return;
    }
    config_.rateEnabled = on;
    SP_LOG_INFO(QStringLiteral("Player"),
                on ? QStringLiteral("本端变速开关已开启") : QStringLiteral("本端变速开关已关闭"));
    emit seekRateCapabilityChanged();
}

void PlayerRuntime::setAutoPlay(bool on)
{
    if (autoPlay_ == on) {
        return;
    }
    autoPlay_ = on;
    autoPlayIssuedFor_ = 0;
    autoPlayWatchPlayback_ = 0;
    autoPlayDeadlineUs_ = 0;
    autoPlayAttemptUs_ = 0;
    if (on) {
        autoPlaySkipped_.clear();
        autoPlayTargetHash_.clear();
    } else {
        // 关掉自动播放就不再挂起重试。
        advancePending_ = false;
        advanceRetryAtUs_ = 0;
        advanceAttempts_ = 0;
    }
    SP_LOG_INFO(QStringLiteral("Player"),
                on ? QStringLiteral("自动播放已开启") : QStringLiteral("自动播放已关闭"));
    emit autoPlayChanged(on);
    emit materialLibraryStatus(on ? QStringLiteral("自动播放已开启：按播放列表顺序播放")
                                  : QStringLiteral("自动播放已关闭"));
    maybeReportPlaybackSnapshot(adapter_.status(), true);
}

void PlayerRuntime::armReconnect()
{
    if (!running_ || !autoReconnect_) {
        reconnectTimer_.stop();
        return;
    }
    reconnectTimer_.start();
}

void PlayerRuntime::setAutoReconnect(bool on)
{
    if (autoReconnect_ == on) {
        return;
    }
    autoReconnect_ = on;
    if (!on) {
        reconnectTimer_.stop();
    } else if (running_ && controller_.client().state() != sdk::ClientState::Ready) {
        // 打开开关时若当前已断开，立刻重新进入重连节奏。
        armReconnect();
    }
    SP_LOG_INFO(QStringLiteral("Network"),
                on ? QStringLiteral("断线自动重连已开启")
                   : QStringLiteral("断线自动重连已关闭"));
}

bool PlayerRuntime::localLibraryComplete()
{
    const fileserver::ManifestData& manifest = materials_.manifest();
    if (manifest.materials.empty()) {
        return false;
    }
    for (const fileserver::MaterialEntry& entry : manifest.materials) {
        sdk::MaterialSpec spec;
        spec.materialId = entry.materialId;
        spec.sha256 = entry.sha256;
        spec.sizeBytes = entry.sizeBytes;
        std::string localPath;
        // lookup 会做文件存在 + 尺寸校验；有任何一项缺失就进入同步阶段。
        if (!materials_.lookup(spec, localPath)) {
            return false;
        }
    }
    return true;
}

void PlayerRuntime::pumpMaterialStartupCheck()
{
    if (materialCheckDone_) {
        return;
    }
    // 清单/文件由独立 sp_fileserver 同步到本地目录，这里周期性重读清单。
    if (!fileChannelReady_) {
        return;
    }
    const protocol::MonoUs now = steadyNowUs();
    if (materialCheckStatusAtUs_ == 0 || now - materialCheckStatusAtUs_ >= 2'000'000) {
        materialCheckStatusAtUs_ = now;
        (void)materials_.refresh();
        (void)lightingMaterials_.refresh();
    }
    const auto views = materials_.materials();
    // 清单已收到但素材库为空：没有可下载文件，提示用户并正常进房，避免永久卡在检查状态。
    const bool libraryEmpty = views.empty() && materials_.libraryLoaded();
    if (views.empty() && !libraryEmpty) {
        if (materialCheckStatusAtUs_ == 0 || now - materialCheckStatusAtUs_ >= 2'000'000) {
            materialCheckStatusAtUs_ = now;
            emit materialLibraryStatus(QStringLiteral("启动检查：等待素材清单同步"));
        }
        return;
    }

    std::size_t pending = 0;
    std::size_t errors = 0;
    std::uint64_t totalBytes = 0;
    std::uint64_t doneBytes = 0;
    std::string activeId;
    int activeProgress = 0;
    for (const fileserver::MaterialView& view : views) {
        totalBytes += view.entry.sizeBytes;
        if (view.cacheState == fileserver::CacheState::Ready) {
            doneBytes += view.entry.sizeBytes;
            continue;
        }
        ++pending;
        if (view.cacheState == fileserver::CacheState::Error) {
            ++errors;
        } else if (view.cacheState == fileserver::CacheState::Downloading) {
            const int progress = qBound(0, view.downloadProgress, 100);
            doneBytes += view.entry.sizeBytes * static_cast<std::uint64_t>(progress) / 100;
            if (activeId.empty()) {
                activeId = view.entry.materialId;
                activeProgress = progress;
            }
        }
    }
    // 1 秒窗口采样，得到整体下载速度。
    if (progressSampleAtUs_ == 0 || doneBytes < progressSampleBytes_) {
        progressSampleAtUs_ = now;
        progressSampleBytes_ = doneBytes;
    } else if (now - progressSampleAtUs_ >= 1'000'000) {
        const double seconds = (now - progressSampleAtUs_) / 1'000'000.0;
        if (seconds > 0.0) {
            downloadBytesPerSec_ =
                static_cast<double>(doneBytes - progressSampleBytes_) / seconds;
        }
        progressSampleAtUs_ = now;
        progressSampleBytes_ = doneBytes;
    }
    if (pending == 0) {
        materialCheckDone_ = true;
        startupPhase_ = StartupPhase::InRoom;
        controller_.setAdmissionOpen(true);
        const QString doneText = libraryEmpty
            ? QStringLiteral("本地没有素材文件，素材库为空，请先添加/上传素材")
            : QStringLiteral("启动检查完成：%1 项素材全部就绪，可以进房起播")
                  .arg(views.size());
        SP_LOG_INFO(QStringLiteral("Material"), doneText);
        emit materialLibraryStatus(doneText);
        // 文件全部就绪后才进房；连接失败时按 3 秒节流重试。
        const sdk::ClientState state = controller_.client().state();
        if (!controller_.client().isReady() &&
            state != sdk::ClientState::Connecting &&
            state != sdk::ClientState::Handshaking &&
            (joinRetryAtUs_ == 0 || now >= joinRetryAtUs_)) {
            joinRetryAtUs_ = now + 3'000'000;
            if (!controller_.connect()) {
                SP_LOG_WARN(QStringLiteral("Network"),
                            QStringLiteral("素材就绪后进房连接失败，3 秒后重试"));
            }
        }
        return;
    }
    startupPhase_ = StartupPhase::FileSync;

    // 下载失败项定期重新拉清单并重新排队，避免启动检查永久卡住。
    if (errors > 0 &&
        (materialCheckRetryAtUs_ == 0 || now >= materialCheckRetryAtUs_)) {
        materialCheckRetryAtUs_ = now + 10'000'000;
        (void)materials_.refresh();
    }
    if (materialCheckStatusAtUs_ == 0 || now - materialCheckStatusAtUs_ >= 2'000'000) {
        materialCheckStatusAtUs_ = now;
        const int percent = totalBytes > 0
            ? static_cast<int>(doneBytes * 100 / totalBytes)
            : 0;
        QStringList parts;
        parts << QStringLiteral("素材同步中 %1%").arg(percent);
        parts << QStringLiteral("%1/%2 MB")
                     .arg(doneBytes / (1024.0 * 1024.0), 0, 'f', 1)
                     .arg(totalBytes / (1024.0 * 1024.0), 0, 'f', 1);
        parts << QStringLiteral("%1/%2 项")
                     .arg(views.size() - pending)
                     .arg(views.size());
        if (downloadBytesPerSec_ >= 1024.0 * 1024.0) {
            parts << QStringLiteral("%1 MB/s")
                         .arg(downloadBytesPerSec_ / (1024.0 * 1024.0), 0, 'f', 1);
        } else if (downloadBytesPerSec_ >= 1024.0) {
            parts << QStringLiteral("%1 KB/s")
                         .arg(downloadBytesPerSec_ / 1024.0, 0, 'f', 0);
        }
        if (!activeId.empty()) {
            parts << QStringLiteral("当前 %1 %2%")
                         .arg(QString::fromStdString(activeId).left(20))
                         .arg(activeProgress);
        }
        if (errors > 0) {
            parts << QStringLiteral("%1 项失败重试中").arg(errors);
        }
        const QString text = parts.join(QStringLiteral(" · "));
        SP_LOG_INFO(QStringLiteral("Material"), text);
        emit materialLibraryStatus(text);
    }
}

void PlayerRuntime::maybeAutoSelectPlaylist()
{
    // 起始状态未完成：素材文件未全部就绪，禁止自动选播。
    if (!materialCheckDone_) {
        return;
    }
    // 自动选首项默认关闭：启动后停在起点，等待用户手动选素材或起播指令。
    if (!autoSelectPlaylist_) {
        return;
    }
    // 服务端统一起播（到点起播）开启时，首项由服务端下发，客户端不再抢跑。
    if (controller_.scheduledStartEnabled()) {
        return;
    }
    if (config_.client.role != protocol::Role::Host || !controller_.client().isReady() ||
        !fileChannelReady_ || controller_.playbackId() != 0) {
        return;
    }
    const auto views = materials_.materials();
    if (views.empty()) {
        return;
    }
    const std::string& firstHash = views.front().entry.sha256;
    // 每个库版本只自动选中一次；首项变化（库重排）时允许重新选中。
    if (autoSelectAttempted_ && autoSelectHash_ == firstHash) {
        return;
    }
    if (!sdk::gates::allow(sdk::gates::Gate::AutoSelect,
                           "自动选播首项",
                           firstHash)) {
        autoSelectAttempted_ = true;
        autoSelectHash_ = firstHash;
        return;
    }
    if (selectFirstPlaylistItem()) {
        emit materialLibraryStatus(
            QStringLiteral("已自动选中播放列表首项：%1，等待同步就绪")
                .arg(utf8(views.front().entry.materialId)));
        emit playbackTargetChanged();
    }
}

PlayerRuntime::AdvanceOutcome PlayerRuntime::tryAdvancePlaylist()
{
    if (config_.client.role != protocol::Role::Host || controller_.playbackId() == 0) {
        return AdvanceOutcome::NotNeeded;
    }
    // 起始检查未完成：续播目标文件可能未就绪，退避等待而不是带缺文件起播。
    if (!materialCheckDone_) {
        return AdvanceOutcome::Retry;
    }
    // 自动播放关闭：停在当前末帧，播放指针不移动，等待人工操作。
    if (!autoPlay_) {
        emit materialLibraryStatus(QStringLiteral("播放结束（自动播放已关闭）"));
        // 播放完就是终态，按停止同步：否则服务端只会看到"播放中->未播放"，
        // 把房间记为暂停，分播也跟着停在暂停态，与主播的"已结束"不一致。
        (void)controller_.stop();
        return AdvanceOutcome::NotNeeded;
    }

    const auto views = materials_.materials();
    if (views.empty()) {
        // 素材库可能仍在首次同步：稍后重试，不要就此停住。
        return AdvanceOutcome::Retry;
    }
    std::vector<std::string> hashes;
    hashes.reserve(views.size());
    QStringList names;
    for (const fileserver::MaterialView& view : views) {
        hashes.push_back(view.entry.sha256);
        names.push_back(utf8(view.entry.materialId));
    }

    std::vector<bool> skip(hashes.size(), false);
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        skip[i] = autoPlaySkipped_.count(hashes[i]) > 0;
    }
    // 当前序号：优先本轮目标素材（打开失败时 preparedHash 已清空），其次按哈希定位，
    // 再退回服务端指针，最后用最近一次实际请求的序号——避免"失败即回到首项"。
    const std::string currentHash = autoPlayTargetHash_.empty()
        ? controller_.preparedMaterialHash()
        : autoPlayTargetHash_;
    int index = static_cast<int>(controller_.playlistIndex());
    if (index < 0 || index >= static_cast<int>(hashes.size())) {
        index = -1;
    }
    if (!currentHash.empty()) {
        const int located = sdk::playlistIndexOf(hashes, currentHash);
        if (located >= 0) {
            index = located;
        }
    }
    if (index < 0 && lastIssuedIndex_ >= 0 &&
        lastIssuedIndex_ < static_cast<int>(hashes.size())) {
        index = lastIssuedIndex_;
    }
    // 单曲循环：指针不动，重播当前；列表循环：末尾回到第一项；
    // 顺序播放：推进到最后一项后停止。
    const int target = sdk::playlistAdvanceIndex(static_cast<int>(hashes.size()), index,
                                                 loopMode_, skip);
    if (target < 0) {
        emit materialLibraryStatus(loopMode_ == 0
            ? QStringLiteral("顺序播放结束：已停在列表末尾")
            : QStringLiteral("自动播放已停止：无可播放素材"));
        suppressAutoAdvance_ = true;
        (void)controller_.stop();
        return AdvanceOutcome::NotNeeded;
    }
    if (!selectMaterial(hashes[static_cast<std::size_t>(target)])) {
        // 文件通道瞬断/请求被拒：交给退避重试，别让这一轮永久停住。
        return AdvanceOutcome::Retry;
    }
    emit materialLibraryStatus(
        QStringLiteral("播放结束，准备下一项：%1").arg(names.value(target)));
    emit playbackTargetChanged();
    return AdvanceOutcome::Issued;
}

void PlayerRuntime::armAdvance()
{
    advancePending_ = true;
    advanceRetryAtUs_ = 0;
    advanceAttempts_ = 0;
}

void PlayerRuntime::pumpAdvance(protocol::MonoUs nowUs)
{
    if (!advancePending_ || !autoPlay_ || !running_) {
        return;
    }
    // 必须等本轮完全收尾（含轮间窗口）再续播：服务端在自动播放模式下
    // 会拒绝轮次进行中的点选，过早发请求只会被拒后反复退避。
    if (controller_.phase() != protocol::Phase::Idle) {
        return;
    }
    if (advanceRetryAtUs_ != 0 && nowUs < advanceRetryAtUs_) {
        return;
    }
    if (!sdk::gates::allow(sdk::gates::Gate::AutoAdvance,
                           "自动续播推进播放列表",
                           "attempts=" + std::to_string(advanceAttempts_))) {
        advancePending_ = false;
        advanceRetryAtUs_ = 0;
        advanceAttempts_ = 0;
        return;
    }
    switch (tryAdvancePlaylist()) {
    case AdvanceOutcome::Issued:
    case AdvanceOutcome::NotNeeded:
        advancePending_ = false;
        advanceRetryAtUs_ = 0;
        advanceAttempts_ = 0;
        return;
    case AdvanceOutcome::Retry:
        break;
    }
    scheduleAdvanceRetry(nowUs);
}

void PlayerRuntime::scheduleAdvanceRetry(protocol::MonoUs nowUs)
{
    ++advanceAttempts_;
    protocol::MonoUs delay = kAdvanceRetryBaseUs;
    for (int i = 1; i < advanceAttempts_ && delay < kAdvanceRetryMaxUs; ++i) {
        delay *= 2;
    }
    if (delay > kAdvanceRetryMaxUs) {
        delay = kAdvanceRetryMaxUs;
    }
    advanceRetryAtUs_ = nowUs + delay;
    // 只记录前几次与低频进度，避免断线期间刷屏。
    if (advanceAttempts_ <= 3 || advanceAttempts_ % 30 == 0) {
        SP_LOG_WARN(QStringLiteral("Player"),
                    QStringLiteral("自动续播未成功，%1 ms 后重试（第 %2 次）")
                        .arg(delay / 1000)
                        .arg(advanceAttempts_));
    }
}

void PlayerRuntime::maybeAutoPlay()
{
    if (config_.client.role != protocol::Role::Host || !autoPlay_ ||
        !controller_.client().isReady()) {
        return;
    }
    const protocol::PlaybackId playbackId = controller_.playbackId();
    if (playbackId == 0) {
        return;
    }

    const bool ready = playlistPrepared();
    const protocol::MonoUs nowUs = steadyNowUs();
    if (!ready) {
        if (autoPlayWatchPlayback_ != playbackId) {
            autoPlayWatchPlayback_ = playbackId;
            autoPlayDeadlineUs_ = nowUs + kAutoPlayReadyTimeoutUs;
            return;
        }
        if (autoPlayDeadlineUs_ != 0 && nowUs >= autoPlayDeadlineUs_) {
            const std::string hash = autoPlayTargetHash_.empty()
                ? controller_.preparedMaterialHash()
                : autoPlayTargetHash_;
            const QString name = hash.empty() ? QStringLiteral("未知素材")
                                              : materialName(materials_, hash);
            if (!hash.empty()) {
                autoPlaySkipped_.insert(hash);
            }
            autoPlayWatchPlayback_ = 0;
            autoPlayDeadlineUs_ = 0;
            SP_LOG_WARN(QStringLiteral("Player"),
                        QStringLiteral("自动播放跳过异常素材：%1（预热超时）").arg(name));
            emit materialLibraryStatus(
                QStringLiteral("自动播放跳过异常素材：%1").arg(name));
            // 下一项同样可能因通道瞬断选不出来，统一走可重试的续播入口。
            armAdvance();
        }
        return;
    }

    autoPlayWatchPlayback_ = 0;
    autoPlayDeadlineUs_ = 0;
    if (autoPlayIssuedFor_ == playbackId) {
        return;
    }
    // 点选素材触发的自动起播可能已先一步发出 Play，避免重复提交。
    if (controller_.playing()) {
        autoPlayIssuedFor_ = playbackId;
        return;
    }
    if (autoPlayAttemptUs_ != 0 && nowUs >= autoPlayAttemptUs_ &&
        nowUs - autoPlayAttemptUs_ < kAutoPlayRetryIntervalUs) {
        return;
    }
    autoPlayAttemptUs_ = nowUs;
    if (!sdk::gates::allow(sdk::gates::Gate::AutoPlay,
                           "自动播放起播",
                           "playbackId=" + std::to_string(playbackId))) {
        return;
    }
    SP_LOG_INFO("Runtime", "play() called");
    if (!controller_.play()) {
        return;
    }
    autoPlayIssuedFor_ = playbackId;

    const auto views = materials_.materials();
    std::vector<std::string> hashes;
    hashes.reserve(views.size());
    for (const fileserver::MaterialView& view : views) {
        hashes.push_back(view.entry.sha256);
    }
    const int index = sdk::playlistIndexOf(hashes, controller_.preparedMaterialHash());
    const QString name = materialName(materials_, controller_.preparedMaterialHash());
    SP_LOG_INFO(QStringLiteral("Player"),
                QStringLiteral("自动播放：%1（%2/%3，Playback %4）")
                    .arg(name)
                    .arg(index + 1)
                    .arg(hashes.size())
                    .arg(playbackId));
    emit materialLibraryStatus(
        QStringLiteral("自动播放：%1（%2/%3）").arg(name).arg(index + 1).arg(hashes.size()));
}

void PlayerRuntime::onLibraryChanged()
{
    // 首次同步会逐项触发本回调（大批量时可达数千次），仅在内容真正变化时记一条日志。
    QString signature;
    const auto& entries = materials_.materials();
    for (const auto& entry : entries) {
        signature += QString::fromStdString(entry.entry.materialId);
        signature += QLatin1Char(':');
        signature += QString::fromStdString(entry.entry.sha256);
        signature += QLatin1Char(':');
        signature += QString::number(qulonglong(entry.entry.sizeBytes));
        signature += QLatin1Char('\n');
    }
    if (signature != materialSignature_) {
        materialSignature_ = signature;
        SP_LOG_INFO(QStringLiteral("Material"),
                    QStringLiteral("素材库已更新：%1 项").arg(entries.size()));
    }
    // 不在这里清自动选播标记：首次同步会逐项触发本回调（下载每完成一项都会来一次），
    // 清标记会让自动选播在空闲期反复重发 MaterialSelect，准备过程永远无法完成。
    // 首项变化时的重新选中由 maybeAutoSelectPlaylist() 按 hash 判断。
    emit materialLibraryChanged();
}

void PlayerRuntime::onLibraryStatus(const std::string& message)
{
    SP_LOG_INFO(QStringLiteral("Material"), utf8(message));
    emit materialLibraryStatus(utf8(message));
}

void PlayerRuntime::onUploadProgress(const std::string& materialHash,
                                     std::uint64_t offset,
                                     std::uint64_t sizeBytes)
{
    const auto found = uploadInFlight_.find(materialHash);
    if (found == uploadInFlight_.end()) {
        return;
    }
    const QString& name = found->second.name;
    if (sizeBytes != 0 && offset >= sizeBytes) {
        SP_LOG_INFO(QStringLiteral("Material"), QStringLiteral("等待服务器确认：%1").arg(name));
        emit materialUploadState(QStringLiteral("等待服务器确认  %1").arg(name));
        return;
    }
    const int progress = sizeBytes == 0
        ? 0
        : static_cast<int>(static_cast<long double>(offset) * 100.0L / sizeBytes);
    SP_LOG_DEBUG(QStringLiteral("Material"),
                 QStringLiteral("上传进度 %1%：%2").arg(progress).arg(name));
    const int position =
        uploadBatchFinished_ + static_cast<int>(uploadInFlight_.size());
    emit materialUploadState(
        QStringLiteral("上传中 [%1/%2] %3%  %4")
            .arg(position)
            .arg(std::max(uploadBatchTotal_, position))
            .arg(progress)
            .arg(name));
}

void PlayerRuntime::onDownloadProgress(const std::string& materialId,
                                       std::uint64_t received,
                                       std::uint64_t sizeBytes,
                                       bool finished)
{
    const QString name = utf8(materialId);
    if (finished) {
        downloadProgressShown_.erase(materialId);
        SP_LOG_INFO(QStringLiteral("Material"), QStringLiteral("下载完成：%1").arg(name));
        emit materialDownloadState(QStringLiteral("下载完成  %1").arg(name));
        return;
    }
    const int progress = sizeBytes == 0
        ? 0
        : static_cast<int>(static_cast<long double>(received) * 100.0L / sizeBytes);
    int& shown = downloadProgressShown_[materialId];
    if (progress < 100 && progress - shown < 5) {
        return;
    }
    shown = progress;
    SP_LOG_DEBUG(QStringLiteral("Material"),
                 QStringLiteral("下载进度 %1%：%2").arg(progress).arg(name));
    emit materialDownloadState(QStringLiteral("下载中 %1%  %2").arg(progress).arg(name));
}

void PlayerRuntime::onMaterialOperationResult(
    const protocol::MaterialOperationResult& result)
{
    const QString detail = result.message.empty()
        ? QString()
        : QStringLiteral("：%1").arg(utf8(result.message));
    if (result.operation == protocol::MaterialOperation::Upload) {
        const std::string hash =
            QString::fromStdString(result.materialHash).toLower().toStdString();
        const auto found = uploadInFlight_.find(hash);
        if (found == uploadInFlight_.end()) {
            // 不是本端在途上传（例如其它主播会话的回执）。
            return;
        }
        const QString name = found->second.name;
        uploadInFlight_.erase(found);
        ++uploadBatchFinished_;
        if (result.success) {
            SP_LOG_INFO(QStringLiteral("Material"), QStringLiteral("上传完成：%1").arg(name));
        } else {
            SP_LOG_ERROR(QStringLiteral("Material"),
                         QStringLiteral("上传失败：%1%2").arg(name, detail));
        }
        emit materialUploadState(result.success
                                     ? QStringLiteral("上传完成  %1").arg(name)
                                     : QStringLiteral("上传失败  %1%2").arg(name, detail));
        pumpHostUploads();
        return;
    }

    const QString name = materialName(materials_, result.materialHash);
    if (result.operation == protocol::MaterialOperation::Delete) {
        if (result.success) {
            SP_LOG_INFO(QStringLiteral("Material"), QStringLiteral("已删除素材：%1").arg(name));
        } else {
            SP_LOG_ERROR(QStringLiteral("Material"),
                         QStringLiteral("删除素材失败：%1%2").arg(name, detail));
        }
        emit materialLibraryStatus(result.success
                                       ? QStringLiteral("已删除素材  %1").arg(name)
                                       : QStringLiteral("删除素材失败  %1%2").arg(name, detail));
    } else if (result.operation == protocol::MaterialOperation::Select) {
        if (result.success) {
            SP_LOG_INFO(QStringLiteral("Material"), QStringLiteral("已选择播放：%1").arg(name));
        } else {
            SP_LOG_ERROR(QStringLiteral("Material"),
                         QStringLiteral("选择播放失败：%1%2").arg(name, detail));
            // 续播请求被服务端拒绝：重新挂起，由退避重试继续推进。
            const std::string failedHash =
                QString::fromStdString(result.materialHash).toLower().toStdString();
            if (config_.client.role == protocol::Role::Host && autoPlay_ &&
                failedHash == QString::fromStdString(autoPlayTargetHash_)
                                  .toLower()
                                  .toStdString()) {
                // 不能 armAdvance()：那会清零退避计数，导致每 10ms 重试一次。
                advancePending_ = true;
                scheduleAdvanceRetry(steadyNowUs());
            }
        }
        emit materialLibraryStatus(result.success
                                       ? QStringLiteral("已选择播放  %1").arg(name)
                                       : QStringLiteral("选择播放失败  %1%2").arg(name, detail));
    }
}



void PlayerRuntime::onUploadAborted(const std::string& materialHash,
                                    const std::string& message)
{
    const auto found = uploadInFlight_.find(materialHash);
    if (found == uploadInFlight_.end()) {
        return;
    }
    // 发送失败通常是通道抖动：重新排队等待重连，不计入失败数。
    UploadCandidate candidate = found->second;
    uploadInFlight_.erase(found);
    uploadReady_.push_front(candidate);
    SP_LOG_WARN(QStringLiteral("Material"),
                QStringLiteral("上传中断，等待重连后继续：%1：%2")
                    .arg(candidate.name, utf8(message)));
    emit materialUploadState(
        QStringLiteral("上传中断，等待重连：%1").arg(candidate.name));
}

void PlayerRuntime::tick()
{
    if (!running_) {
        return;
    }
    adapter_.tick();
    controller_.tick();
    materials_.tick();
    // 客户端 fileserver 异步写清单/文件：周期性重读，让素材列表与本地状态跟上。
    const protocol::MonoUs now = steadyNowUs();
    if (lastLocalLibraryRefreshUs_ == 0 ||
        now - lastLocalLibraryRefreshUs_ >= 2'000'000) {
        lastLocalLibraryRefreshUs_ = now;
        (void)materials_.refresh();
        (void)lightingMaterials_.refresh();
    }
    maybeClockSync();
    maybeLogFrameSample();
    poll();
}

void PlayerRuntime::maybeLogFrameSample()
{
    const protocol::MonoUs now = steadyNowUs();
    if (lastFrameLogUs_ != 0 && now >= lastFrameLogUs_ &&
        now - lastFrameLogUs_ < 1'000'000) {
        return;
    }
    lastFrameLogUs_ = now;
    const sdk::PlayerPortStatus status = adapter_.status();
    if (status.state != sdk::PlayerPortState::Playing &&
        status.state != sdk::PlayerPortState::Paused) {
        return;
    }
    const QString role = config_.client.role == protocol::Role::Replica
        ? QStringLiteral("replica")
        : QStringLiteral("host");
    const qint64 presentAgeMs =
        status.lastFramePresentUs == 0
            ? -1
            : static_cast<qint64>(now - status.lastFramePresentUs) / 1000;
    SP_LOG_DEBUG(QStringLiteral("Sync"),
                 QStringLiteral("[frame] role=%1 pts=%2ms presentAge=%3ms presented=%4 dropped=%5 state=%6")
                     .arg(role)
                     .arg(static_cast<qint64>(status.lastFramePtsUs) / 1000)
                     .arg(presentAgeMs)
                     .arg(static_cast<qint64>(status.presentedFrames))
                     .arg(static_cast<qint64>(status.droppedFrames))
                     .arg(QString::fromLatin1(sdk::playerPortStateName(status.state))));
}

void PlayerRuntime::poll()
{
    const sdk::ClientState clientState = controller_.client().state();
    if (clientState != lastClientState_) {
        lastClientState_ = clientState;
        clientStateSinceUs_ = steadyNowUs();
        SP_LOG_INFO(QStringLiteral("Client"),
                    QStringLiteral("连接状态变更：%1")
                        .arg(QString::fromLatin1(sdk::clientStateName(clientState))));
        emit clientStateChanged(static_cast<int>(clientState));
        if (clientState == sdk::ClientState::Ready) {
            // 重新进房成功：提交当前房号（仅此时才落盘），恢复自动重连行为。
            const protocol::RoomId joinedRoom = controller_.client().config().roomId;
            if (joinedRoom != 0) {
                markRoomJoined(joinedRoom);
            }
            kicked_ = false;
            // 记录加入成功时刻：到首个 Playing 的间隔即“加入起播耗时”。
            joinStartedAtUs_ = steadyNowUs();
            joinStartLogged_ = false;
            const sdk::PlayerClient& client = controller_.client();
            // 素材同步由独立 sp_fileserver 完成，播放器只按会话身份处理房间动作。
            // 服务端支持逐端音量时，加入/重连后主动上报一次初始值。
            portVolumeReported_ = false;
            reportPortVolume(true);
        } else if (clientState == sdk::ClientState::Closed) {
            // 控制连接断开/被踢出房间不等于文件通道断线：保留文件通道，
            // 缺文件时仍可向 fileserver 请求下载，重连进房后只更新会话身份。
            joinStartedAtUs_ = 0;
            joinStartLogged_ = false;
            // Leave 已被服务端确认（或连接已断开）：提交目标房号并进入 3 秒重连。
            if (roomSwitchPhase_ == RoomSwitchPhase::Leaving) {
                enterAfterLeave();
            }
        }
        if (running_ && clientState == sdk::ClientState::Closed &&
            !reconnectTimer_.isActive()) {
            SP_LOG_WARN(QStringLiteral("Network"),
                        QStringLiteral("连接已断开，稍后自动重连并重新同步素材库"));
            armReconnect();
        }
    }

    // 切房看门狗：Leave 1 秒未落定则强断；整个切换 30 秒未完成则回滚。
    if (running_ && roomSwitchPhase_ != RoomSwitchPhase::None) {
        const protocol::MonoUs elapsed = steadyNowUs() - roomSwitchPhaseSinceUs_;
        if (roomSwitchPhase_ == RoomSwitchPhase::Leaving && elapsed >= 1'000'000) {
            SP_LOG_WARN(QStringLiteral("Network"),
                        QStringLiteral("离房回执超时，强制断开并继续切换"));
            controller_.client().abort();
            enterAfterLeave();
        } else if (isRoomSwitchInProgress() && elapsed >= 30'000'000) {
            beginRoomSwitchRollback();
        }
    }

    if (running_ && (clientState == sdk::ClientState::Connecting ||
                     clientState == sdk::ClientState::Handshaking)) {
        const protocol::MonoUs nowUs = steadyNowUs();
        if (clientStateSinceUs_ == 0) {
            clientStateSinceUs_ = nowUs;
        } else if (nowUs >= clientStateSinceUs_ &&
                   nowUs - clientStateSinceUs_ >= kJoinTimeoutUs) {
            clientStateSinceUs_ = nowUs;
            SP_LOG_WARN(QStringLiteral("Network"),
                        QStringLiteral("加入会话超时（%1 秒），强制断开重连")
                            .arg(kJoinTimeoutUs / 1'000'000));
            // 只重连控制通道，文件通道保持打开（下载不中断）。
            controller_.disconnect();
            if (!reconnectTimer_.isActive()) {
                armReconnect();
            }
        }
    } else {
        clientStateSinceUs_ = 0;
    }

    const sdk::PlayerPortStatus status = adapter_.status();
    // 起始状态优先：文件检查通过后才允许自动选播/起播。
    pumpMaterialStartupCheck();
    // 主播启动/长期空闲：自动选中播放列表首项并预热，用户只需点一次播放。
    maybeAutoSelectPlaylist();
    if (status.state == sdk::PlayerPortState::Ready) {
        // 新一轮素材已就绪，允许后续自然结束时继续自动切歌。
        suppressAutoAdvance_ = false;
        advancePending_ = false;
        advanceRetryAtUs_ = 0;
        advanceAttempts_ = 0;
    }
    if (status.state == sdk::PlayerPortState::Playing) {
        // 已经开播（人工或自动推进到位），取消挂起的续播重试。
        advancePending_ = false;
        advanceRetryAtUs_ = 0;
        advanceAttempts_ = 0;
    }
    const bool flagsChanged = status.state != lastPlayerState_ ||
        status.firstFrameReady != lastFirstFrameReady_ ||
        status.audioAvailable != lastAudioAvailable_ ||
        status.clockQualityOk != lastClockQualityOk_;
    // 播放中位置持续推进，按 50ms 粒度上报，避免 UI 位置停在起播瞬间。
    const bool positionMoved = status.positionUs != lastPositionUs_ &&
        (status.positionUs < lastPositionUs_ ||
         status.positionUs - lastPositionUs_ >= 50'000);
    if (status.state == sdk::PlayerPortState::Playing ||
        status.state == sdk::PlayerPortState::Paused) {
        if (lastPlayerState_ != sdk::PlayerPortState::Playing &&
            lastPlayerState_ != sdk::PlayerPortState::Paused) {
            snapshotGraceUntilUs_ = steadyNowUs() + 1'000'000;
        }
    }
    // 自然播放结束：先向服务端补发停止终态，再按循环模式准备下一项。
    const bool naturallyEnded = lastPlayerState_ == sdk::PlayerPortState::Playing &&
        (status.state == sdk::PlayerPortState::Stopped ||
         status.state == sdk::PlayerPortState::Idle);
    if (naturallyEnded) {
        // 两端统一：自己解码到 EOS 就清屏待机，不依赖 Stop 广播与适配器停机时序。
        emit videoFrameReady(VideoFrame());
        maybeReportPlaybackSnapshot(status, true);
        if (!suppressAutoAdvance_) {
            armAdvance();
        }
    } else {
        maybeReportPlaybackSnapshot(status, status.state != lastPlayerState_);
    }
    // 续播失败（文件通道瞬断、选择被拒）时按退避重试，直到选出下一项。
    pumpAdvance(steadyNowUs());

    const protocol::PlaybackId playbackId = controller_.playbackId();
    bool targetChanged = false;
    if (playbackId != lastPlaybackId_) {
        lastPlaybackId_ = playbackId;
        // 新一轮已建立（可能是服务端/人工推进），作废掉待重试的续播。
        advancePending_ = false;
        advanceRetryAtUs_ = 0;
        advanceAttempts_ = 0;
        SP_LOG_INFO(QStringLiteral("Sync"),
                    QStringLiteral("轮次变更：Playback %1，素材 %2")
                        .arg(playbackId)
                        .arg(materialName(materials_, controller_.preparedMaterialHash())));
        targetChanged = true;
    }
    const std::string& preparedHash = controller_.preparedMaterialHash();
    if (preparedHash != lastPreparedHash_) {
        lastPreparedHash_ = preparedHash;
        if (!preparedHash.empty()) {
            SP_LOG_INFO(QStringLiteral("Sync"),
                        QStringLiteral("预热完成：素材 %1（Playback %2）")
                            .arg(materialName(materials_, preparedHash))
                            .arg(playbackId));
        }
        // 切歌时 Prepare 先于起播到达：此时就刷新播放列表指针，不必等真正开播。
        targetChanged = true;
    }
    if (targetChanged) {
        emit playbackTargetChanged();
    }
    maybeAutoPlay();

    if (flagsChanged || positionMoved) {
        if (flagsChanged) {
            SP_LOG_INFO(QStringLiteral("Player"),
                        QStringLiteral("播放状态：%1，位置 %2 ms，首帧 %3，音频 %4，时钟 %5")
                            .arg(QString::fromLatin1(sdk::playerPortStateName(status.state)))
                            .arg(status.positionUs / 1000)
                            .arg(status.firstFrameReady ? QStringLiteral("就绪")
                                                        : QStringLiteral("等待"))
                            .arg(status.audioAvailable ? QStringLiteral("可用")
                                                       : QStringLiteral("不可用"))
                            .arg(status.clockQualityOk ? QStringLiteral("正常")
                                                       : QStringLiteral("等待")));
        }
        if (status.state == sdk::PlayerPortState::Playing && !joinStartLogged_ &&
            joinStartedAtUs_ != 0) {
            joinStartLogged_ = true;
            SP_LOG_INFO(QStringLiteral("Sync"),
                        QStringLiteral("加入起播耗时：%1 ms（加入成功到本地出画）")
                            .arg((steadyNowUs() - joinStartedAtUs_) / 1000));
        }
        const sdk::PlayerPortState previousPortState = lastPlayerState_;
        lastPlayerState_ = status.state;
        lastFirstFrameReady_ = status.firstFrameReady;
        lastAudioAvailable_ = status.audioAvailable;
        lastClockQualityOk_ = status.clockQualityOk;
        lastPositionUs_ = status.positionUs;
        if (timecodeOutputs_) {
            const bool transportChanged = previousPortState != status.state;
            // 暂停/停止状态下位置跳变即 seek：也要补发全帧（播放中的 seek 由帧 PTS
            // 跳变在 MIDI 输出内部捕获）。
            const bool seekedWhileIdle = !transportChanged && positionMoved &&
                (status.state == sdk::PlayerPortState::Paused ||
                 status.state == sdk::PlayerPortState::Stopped);
            if (transportChanged || seekedWhileIdle) {
                timecodeOutputs_->notifyTransport(static_cast<int>(status.state),
                                                  static_cast<std::int64_t>(status.positionUs));
            }
        }
        emit playbackStateChanged(static_cast<int>(status.state),
                                  static_cast<qint64>(status.positionUs),
                                  status.firstFrameReady,
                                  status.audioAvailable,
                                  status.clockQualityOk);
    }

    const std::string& error = controller_.lastError();
    if (error != lastError_) {
        lastError_ = error;
        if (!error.empty()) {
            SP_LOG_ERROR(QStringLiteral("Player"), QString::fromStdString(error));
            emit runtimeError(QString::fromStdString(error));
        }
    }

    // 灯光插件运行期错误：变化时刷新 UI，不影响播放主链路。
    if (lightingPlugin_ != nullptr && lightingPlugin_->lastError != nullptr) {
        const std::string lightingError =
            lightingPlugin_->lastError(lightingPlugin_->context);
        if (!lightingError.empty() && lightingError != lastLightingError_) {
            lastLightingError_ = lightingError;
            SP_LOG_WARN(QStringLiteral("Lighting"), QString::fromStdString(lightingError));
            emit lightingStateChanged();
        }
    }

    if (controller_.client().clockSynced()) {
        const std::int64_t offset = controller_.client().clockOffsetUs();
        const std::uint64_t rtt = controller_.client().clockRttUs();
        if (!clockEmitted_ || offset != lastClockOffsetUs_ || rtt != lastClockRttUs_) {
            clockEmitted_ = true;
            lastClockOffsetUs_ = offset;
            lastClockRttUs_ = rtt;
            SP_LOG_DEBUG(QStringLiteral("Clock"),
                         QStringLiteral("校时偏移 %1 ms，RTT %2 ms")
                             .arg(offset / 1000)
                             .arg(rtt / 1000));
            emit clockSynced(static_cast<qint64>(offset),
                             static_cast<quint64>(rtt));
        }
    }

    // 分播侧展示服务端镜像下来的主播工具栏状态，便于对齐验证。
    if (config_.client.role == protocol::Role::Replica) {
        const int loop = static_cast<int>(controller_.mirrorPlaylistLoop());
        const bool autoPlay = controller_.mirrorAutoPlay();
        if (loop != loopMode_) {
            // 分播本端不发起循环模式切换，只跟随房间镜像刷新显示。
            loopMode_ = loop;
            emit loopModeChanged(loop);
        }
        if (!mirrorLogged_ || loop != lastMirrorLoop_ || autoPlay != lastMirrorAuto_) {
            mirrorLogged_ = true;
            lastMirrorLoop_ = loop;
            lastMirrorAuto_ = autoPlay;
            SP_LOG_DEBUG(QStringLiteral("Sync"),
                         QStringLiteral("分播镜像状态：循环模式=%1 自动播放=%2")
                             .arg(loop)
                             .arg(autoPlay ? QStringLiteral("开") : QStringLiteral("关")));
        }
    }
}

void PlayerRuntime::resetHostSnapshotState()
{
    // 出房：快照上报会话随之销毁，重新进房时从零开始。
    lastSnapshotMonoUs_ = 0;
    lastSnapshotCheckPositionUs_ = 0;
    lastSnapshotReportedPlaying_ = false;
    snapshotGraceUntilUs_ = 0;
}

void PlayerRuntime::maybeReportPlaybackSnapshot(const sdk::PlayerPortStatus& status, bool force)
{
    // 主播快照只在“人在房间内”时存在：出房后立即停止，不再向服务端上报。
    if (config_.client.role != protocol::Role::Host || joinedRoomId_ == 0 ||
        !controller_.client().isReady() || controller_.epoch() == 0 ||
        controller_.playbackId() == 0) {
        return;
    }
    const bool playing = status.state == sdk::PlayerPortState::Playing;
    const bool paused = status.state == sdk::PlayerPortState::Paused;
    // R-30：暂停只是播放器暂停，不是上报暂停；暂停期间照常按兜底频率上报全量状态
    // （时间位置不前进，I 帧触发自然不产生）。停止只补发一次终态，避免服务端一直停在「播放中」。
    if (!playing && !paused) {
        if (!lastSnapshotReportedPlaying_) {
            return;
        }
        force = true;
    }

    const protocol::MonoUs nowUs = steadyNowUs();
    if (nowUs < snapshotGraceUntilUs_) {
        return;
    }
    // R-30：关键帧只决定频率——到 I 帧立即上报全量状态；无 I 帧按 10Hz 兜底。
    const protocol::PositionUs previousCheckUs = lastSnapshotCheckPositionUs_;
    lastSnapshotCheckPositionUs_ = status.positionUs;
    bool keyframeDue = false;
    MediaContainer* player = mediaPlayer();
    if (config_.snapshotKeyframeTrigger && playing && player != nullptr &&
        status.positionUs > previousCheckUs) {
        const std::int64_t nextKeyframeUs = player->nextKeyframeUs(previousCheckUs);
        keyframeDue = nextKeyframeUs >= 0 && nextKeyframeUs <= status.positionUs;
    }
    if (!force && !keyframeDue && lastSnapshotMonoUs_ != 0 &&
        nowUs - lastSnapshotMonoUs_ < config_.snapshotIntervalUs) {
        return;
    }

    protocol::HostPlaybackSnapshot snapshot;
    snapshot.epoch = controller_.epoch();
    snapshot.playbackId = controller_.playbackId();
    snapshot.controlRev = controller_.appliedControlRev();
    snapshot.playing = playing;
    snapshot.positionUs = status.positionUs;
    snapshot.hostMonoUs = nowUs;
    snapshot.playlistIndex = static_cast<std::uint32_t>(
        controller_.playlistIndex() < 0 ? 0 : controller_.playlistIndex());
    snapshot.frameSeq = status.presentedFrames;
    snapshot.lastFramePtsUs = status.lastFramePtsUs;
    snapshot.playlistLoop =
        static_cast<std::uint8_t>(loopMode_ < 0 ? 0 : (loopMode_ > 2 ? 2 : loopMode_));
    snapshot.autoPlay = autoPlay_;
    // R-28：播放模式与播放状态随全量快照一起报，字段与管家副本同一套。
    snapshot.playbackMode =
        static_cast<std::uint8_t>(controller_.syncStrictness() == 0 ? 0 : 1);
    snapshot.playbackState = playing ? 1 : (paused ? 2 : 0);
    if (player != nullptr) {
        snapshot.volume = static_cast<std::uint8_t>(qBound(0, player->volume(), 100));
        snapshot.muted = player->isMuted();
        // 倍率只认主播端上报（D4）；Follow 分播倍率不参与。
        const int speedPermille = qBound(100, static_cast<int>(player->rate() * 1000.0 + 0.5), 4000);
        snapshot.speedPermille = static_cast<std::uint16_t>(speedPermille);
    } else {
        snapshot.volume = static_cast<std::uint8_t>(qBound(0, volume_, 100));
        snapshot.muted = muted_;
    }

    if (controller_.client().sendHostPlaybackSnapshot(snapshot)) {
        lastSnapshotMonoUs_ = nowUs;
        lastSnapshotReportedPlaying_ = playing;
        SP_LOG_DEBUG(QStringLiteral("Sync"),
                     QStringLiteral("上报主播播放态：%1，位置 %2 ms，controlRev %3")
                         .arg(playing ? QStringLiteral("播放")
                                      : (paused ? QStringLiteral("暂停")
                                                : QStringLiteral("停止")))
                         .arg(status.positionUs / 1000)
                         .arg(snapshot.controlRev));
    }
}

void PlayerRuntime::maybeClockSync()
{
    if (!controller_.client().isReady()) {
        return;
    }
    const protocol::MonoUs now = localNow();
    if (lastClockSyncUs_ != 0 &&
        now >= lastClockSyncUs_ &&
        now - lastClockSyncUs_ < config_.clockSyncIntervalUs) {
        return;
    }
    lastClockSyncUs_ = now;
    controller_.client().requestClockSync();
}

protocol::MonoUs PlayerRuntime::localNow() const
{
    return steadyNowUs();
}

QString PlayerRuntime::debugSyncText() const
{
    const bool replica = config_.client.role == protocol::Role::Replica;
    const sdk::PlayerPortStatus status = adapter_.status();
    const sdk::PlayerClient& client = controller_.client();
    const bool synced = client.clockSynced();
    const qint64 offsetUs = static_cast<qint64>(client.clockOffsetUs());
    const qint64 nowLocalUs = static_cast<qint64>(localNow());

    // 主播时间：主播采样位置按月台投影到“此刻”（按服务端时钟补上采样时延）。
    const protocol::PositionUs hostSampleUs = controller_.hostSamplePositionUs();
    const qint64 hostSampleMonoUs = static_cast<qint64>(controller_.hostSampleMonoUs());
    const bool hostPlaying = controller_.hostSamplePlaying();
    qint64 sampleAgeUs = 0;
    if (hostSampleMonoUs != 0 && synced) {
        sampleAgeUs = nowLocalUs + offsetUs - hostSampleMonoUs;
        if (sampleAgeUs < 0) {
            sampleAgeUs = 0;
        }
    }
    qint64 hostNowUs = static_cast<qint64>(hostSampleUs);
    if (hostPlaying) {
        hostNowUs += sampleAgeUs;
    }
    const qint64 localUs = static_cast<qint64>(status.positionUs);
    // 本端已停止：主播那句也要显示"已停止"，否则会误显示成"已暂停"。
    const bool locallyEnded = status.state == sdk::PlayerPortState::Stopped ||
                              status.state == sdk::PlayerPortState::Idle;
    const QString hostStateText = hostPlaying
        ? QStringLiteral("播放中")
        : (locallyEnded ? QStringLiteral("已停止") : QStringLiteral("已暂停"));

    QString text;
    if (replica) {
        // 分播端身份标识：F12 调试层顶部显示本端名称与 session id。
        const QString clientName = QString::fromStdString(client.config().name);
        text += QStringLiteral("分播端  名称 %1  session %2\n")
                    .arg(clientName.isEmpty() ? QStringLiteral("（未命名）") : clientName)
                    .arg(protocol::isNullGuid(client.sessionId())
                             ? QStringLiteral("--")
                             : QString::fromStdString(protocol::guidToHex(client.sessionId())));
        text += QStringLiteral("主播  %1 s  %2\n")
                    .arg(hostNowUs / 1'000'000.0, 0, 'f', 3)
                    .arg(hostStateText);
        text += QStringLiteral("服务端  时钟偏移 %1 ms  RTT %2 ms  %3\n")
                    .arg(offsetUs / 1000.0, 0, 'f', 1)
                    .arg(static_cast<qint64>(lastClockRttUs_) / 1000.0, 0, 'f', 1)
                    .arg(synced ? QStringLiteral("已同步") : QStringLiteral("未同步"));
        text += QStringLiteral("采样时延  %1 ms\n").arg(sampleAgeUs / 1000.0, 0, 'f', 0);
    } else {
        text += QStringLiteral("主播  %1 s  %2\n")
                    .arg(localUs / 1'000'000.0, 0, 'f', 3)
                    .arg(QString::fromLatin1(sdk::playerPortStateName(status.state)));
        text += QStringLiteral("服务端  时钟偏移 %1 ms  RTT %2 ms  %3\n")
                    .arg(offsetUs / 1000.0, 0, 'f', 1)
                    .arg(static_cast<qint64>(lastClockRttUs_) / 1000.0, 0, 'f', 1)
                    .arg(synced ? QStringLiteral("已同步") : QStringLiteral("未同步"));
    }
    text += QStringLiteral("%1  %2 s  %3\n")
                .arg(replica ? QStringLiteral("分播") : QStringLiteral("本端"))
                .arg(localUs / 1'000'000.0, 0, 'f', 3)
                .arg(QString::fromLatin1(sdk::playerPortStateName(status.state)));
    text += QStringLiteral("差值  主播-本端 %1 ms")
                .arg((hostNowUs - localUs) / 1000.0, 0, 'f', 0);

    // 帧身份三行：用“实际呈现帧 PTS + 呈现时刻”判断是否同一画面，而不是时钟位置。
    const protocol::MonoUs serverNowUs = controller_.localToServerUs(localNow());
    protocol::PositionUs hostFramePtsUs = controller_.hostSampleFramePtsUs();
    protocol::MonoUs hostFramePresentUs = controller_.hostSampleFramePresentServerUs();
    const protocol::PositionUs localFramePtsUs = status.lastFramePtsUs;
    const protocol::MonoUs localFramePresentUs =
        status.lastFramePresentUs == 0 ? 0 : controller_.localToServerUs(status.lastFramePresentUs);
    std::uint64_t hostPresented = controller_.hostSamplePresentedFrames();
    std::uint64_t hostDropped = controller_.hostSampleDroppedFrames();
    if (!replica) {
        // 主播没有“对端时间码”，本端帧即主播帧。
        hostFramePtsUs = localFramePtsUs;
        hostFramePresentUs = localFramePresentUs;
        hostPresented = status.presentedFrames;
        hostDropped = status.droppedFrames;
    }

    const auto frameLine = [](const QString& label,
                              protocol::PositionUs ptsUs,
                              protocol::MonoUs presentServerUs,
                              protocol::MonoUs nowServerUs,
                              std::uint64_t presented,
                              std::uint64_t dropped) {
        if (ptsUs == 0) {
            return QStringLiteral("%1  --  帧数 %2 / 丢 %3\n")
                .arg(label)
                .arg(static_cast<qulonglong>(presented))
                .arg(static_cast<qulonglong>(dropped));
        }
        const qint64 ageMs = presentServerUs == 0 || nowServerUs < presentServerUs
            ? -1
            : static_cast<qint64>(nowServerUs - presentServerUs) / 1000;
        return QStringLiteral("%1  PTS %2 s  呈现 +%3 ms  帧数 %4 / 丢 %5\n")
            .arg(label)
            .arg(ptsUs / 1'000'000.0, 0, 'f', 3)
            .arg(ageMs)
            .arg(static_cast<qulonglong>(presented))
            .arg(static_cast<qulonglong>(dropped));
    };

    text += QStringLiteral("\n");
    text += frameLine(QStringLiteral("主播帧"), hostFramePtsUs, hostFramePresentUs, serverNowUs,
                      hostPresented, hostDropped);
    text += frameLine(QStringLiteral("本端帧"), localFramePtsUs, localFramePresentUs, serverNowUs,
                      status.presentedFrames, status.droppedFrames);
    if (hostFramePtsUs == 0 || localFramePtsUs == 0) {
        text += QStringLiteral("帧差    --  （等待帧遥测）\n");
    } else {
        const auto frameDiffUs =
            static_cast<std::int64_t>(hostFramePtsUs) -
            static_cast<std::int64_t>(localFramePtsUs) +
            (static_cast<std::int64_t>(localFramePresentUs) -
             static_cast<std::int64_t>(hostFramePresentUs));
        const auto presentDiffUs =
            static_cast<std::int64_t>(localFramePresentUs) -
            static_cast<std::int64_t>(hostFramePresentUs);
        const auto planned = controller_.lastStartPlannedServerUs();
        const auto actual = controller_.lastStartActualServerUs();
        text += QStringLiteral("帧差    %1 ms   呈现差 %2 ms   锚点差 %3\n")
                    .arg(frameDiffUs / 1000.0, 0, 'f', 0)
                    .arg(presentDiffUs / 1000.0, 0, 'f', 0)
                    .arg(planned == 0
                             ? QStringLiteral("--")
                             : QString::number(
                                   (static_cast<std::int64_t>(actual) -
                                    static_cast<std::int64_t>(planned)) / 1000));
    }
    text += QStringLiteral("\n%1\n").arg(lightingStatusText());

    // SDK 输出镜像：显示本地监听口收到的包前 32 字节（只读快照，UI 线程取）。
    const sdk::MirrorFrame mirror = sdk::outputMirrorSnapshot();
    QString mirrorText;
    if (!mirror.listening) {
        mirrorText = QStringLiteral("未监听");
    } else if (!mirror.valid) {
        mirrorText = QStringLiteral("等待数据");
    } else {
        QStringList bytes;
        bytes.reserve(static_cast<int>(mirror.bytes));
        for (std::size_t i = 0; i < mirror.bytes; ++i) {
            bytes.push_back(QStringLiteral("%1")
                                .arg(static_cast<int>(mirror.head[i]), 2, 16, QLatin1Char('0'))
                                .toUpper());
        }
        mirrorText = bytes.join(QLatin1Char(' '));
    }
    text += QStringLiteral("SDK OUT  %1\n").arg(mirrorText);
    return text;
}

QString PlayerRuntime::lightingStatusText() const
{
    if (lightingPlugin_ == nullptr) {
        if (lastLightingError_.empty() || lastLightingError_ == "灯光未启用") {
            return QStringLiteral("灯光：未启用");
        }
        return QStringLiteral("灯光：异常（%1）")
            .arg(QString::fromStdString(lastLightingError_));
    }
    if (lightingPlugin_->lastError != nullptr) {
        const std::string error = lightingPlugin_->lastError(lightingPlugin_->context);
        if (!error.empty()) {
            return QStringLiteral("灯光：异常（%1）").arg(QString::fromStdString(error));
        }
    }
    return QStringLiteral("灯光：已接入");
}

protocol::MonoUs PlayerRuntime::hostNow() const
{
    const protocol::MonoUs local = localNow();
    // 回退开关保持旧行为：主播直接用本地时钟（跨机时会与分播错位）。
    if (legacyClockDomain_ && config_.client.role != protocol::Role::Replica) {
        return local;
    }
    const sdk::PlayerClient& client = controller_.client();
    if (!client.clockSynced()) {
        return local;
    }

    const std::int64_t offset = client.clockOffsetUs();
    if (offset >= 0) {
        return local + static_cast<protocol::MonoUs>(offset);
    }
    const auto magnitude =
        static_cast<protocol::MonoUs>(-(offset + 1)) + 1;
    return local > magnitude ? local - magnitude : 0;
}

} // namespace syncplayer::player
