// [SYNCPLAYER v2-gpu] 修改文件：仅非 GPU 模式安装抓帧回调。
// 原始版本见 SyncPlayer-baseline/player/src/QtMultimediaPlayerRuntime.cpp。
#include "syncplayer/player/QtMultimediaPlayerRuntime.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QStringList>

#include <chrono>
#include <cstdlib>
#include <string>
#include <utility>
#include <variant>

#include "syncplayer/model/SyncState.h"
#include "syncplayer/player/media/IVideoDecoder.h"

namespace syncplayer::player {
namespace {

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

// 平板端无灯光/时间码配置；其余字段与服务端展示口径一致。
model::ClientConfig makeClientConfig(const QtMultimediaPlayerRuntimeConfig& config)
{
    model::ClientConfig out;
    out.serverHost = config.serverHost;
    out.serverPort = config.serverPort;
    out.serverBackupPort = config.serverBackupPort;
    out.filePort = config.filePort;
    out.materialSourceDirectory = config.material.sourceDirectory;
    out.materialCacheDirectory = cacheDirectory(config.material).toStdString();
    out.pumpIntervalMs = static_cast<std::uint32_t>(config.pumpIntervalMs);
    out.timecodeIntervalMs =
        static_cast<std::uint32_t>(config.controller.timecodeIntervalUs / 1000);
    out.clockSyncIntervalMs =
        static_cast<std::uint32_t>(config.clockSyncIntervalUs / 1000);
    out.videoDecode = videoDecodePolicyName(videoDecodePolicy());
    return out;
}

QtMultimediaPlayerRuntimeConfig withClientConfigJson(QtMultimediaPlayerRuntimeConfig config)
{
    config.client.configJson = makeClientConfig(config).toJson();
    return config;
}

QString materialName(const fileserver::FileClient& materials, const std::string& hash)
{
    const QString requested = utf8(hash);
    for (const fileserver::MaterialView& view : materials.materials()) {
        if (requested.compare(utf8(view.entry.sha256), Qt::CaseInsensitive) == 0) {
            return utf8(view.entry.materialId);
        }
    }
    return requested.left(12);
}

} // namespace

QtMultimediaPlayerRuntime::QtMultimediaPlayerRuntime(
    QtMultimediaPlayerRuntimeConfig config, QObject* parent)
    : QObject(parent)
    , config_(withClientConfigJson(std::move(config)))
    , player_([this] { return localNow(); },
              [this] { return hostNow(); },
              config_.player,
              this)
    , manifestStore_(QDir(cacheDirectory(config_.material))
                         .filePath(QStringLiteral("fileserver-manifest.json")))
    , fileChannel_(QString::fromStdString(config_.serverHost), config_.filePort)
    , materials_(nativePath(cacheDirectory(config_.material)), manifestStore_)
    , transport_(QString::fromStdString(config_.serverHost), config_.serverPort)
    , controller_(config_.client, player_, materials_, config_.controller)
    , pumpTimer_(this)
{
    {
        const char* legacy = std::getenv("SYNC_LEGACY_CLOCK_DOMAIN");
        legacyClockDomain_ = legacy != nullptr && std::string(legacy) == "1";
    }
    if (!config_.player.gpuVideoOutput) {
        player_.setFrameCallback([this](const QImage& image) {
            emit videoFrameReady(image);
        });
    }
    transport_.setBackupPort(config_.serverBackupPort);
    materials_.attachChannel(fileChannel_);
    materials_.setListener(&controller_);
    materials_.setLibraryListener(this);
    fileChannel_.setSink(this);
    controller_.attachTransport(transport_);
    // 服务端逐端音量（v5.1）：应用后只回执一次，避免音量/静音分两次上报产生中间态。
    controller_.setPortVolumeHandler([this](int volume, bool muted) {
        volume_ = volume < 0 ? 0 : (volume > 100 ? 100 : volume);
        muted_ = muted;
        (void)player_.setVolume(static_cast<std::uint8_t>(volume_));
        (void)player_.setMuted(muted_);
        emit portVolumeChanged(volume_, muted_);
        reportPortVolume(false);
    });
    // 管理员踢出后只重连控制通道、不自动回房；主播离开（reason==2）仍由服务端轮询找空房。
    controller_.setKickedHandler([this](std::uint8_t reason) {
        if (reason != 2) {
            kickedWithoutRejoin_ = true;
        }
        qWarning().noquote() << "kicked reason" << reason
                             << (reason == 2 ? "host left" : "no auto rejoin");
    });
    // 同步诊断日志：打印 seek/clock-nudge 决策，便于定位 4K 卡顿来源。
    controller_.setLogHandler([](const std::string& line) {
        qInfo().noquote() << "Sync" << QString::fromStdString(line);
    });
    // 灯光库明细缓存：仅供客户端状态聚合只读展示，不参与灯光播放路径。
    controller_.setLightingLibraryHandler([this](const protocol::LightingLibrary& library) {
        lightingLibrary_ = library;
        lightingLibrarySet_ = true;
    });
    pumpTimer_.setInterval(config_.pumpIntervalMs > 0 ? config_.pumpIntervalMs : 10);
    QObject::connect(&pumpTimer_, &QTimer::timeout, this, &QtMultimediaPlayerRuntime::tick);

    reconnectTimer_.setSingleShot(true);
    reconnectTimer_.setInterval(3000);
    QObject::connect(&reconnectTimer_, &QTimer::timeout, this, [this] {
        if (!running_ || !autoReconnect_) {
            return;
        }
        if (controller_.client().state() == sdk::ClientState::Closed) {
            // 被管理员踢出后只建链进走廊，不自动 Join/Resume 回房。
            // 本地文件未下载完同样只建链：进房前必须完成启动文件检查。
            controller_.connect(materialCheckDone_ && !kickedWithoutRejoin_);
        }
    });
}

QtMultimediaPlayerRuntime::~QtMultimediaPlayerRuntime()
{
    pumpTimer_.stop();
    fileChannel_.close();
    player_.stop();
    controller_.client().abort();
}

bool QtMultimediaPlayerRuntime::start()
{
    if (running_) {
        return true;
    }
    // 重新启动视为用户主动恢复：清除“被踢后不回房”标记。
    kickedWithoutRejoin_ = false;
    updateHostSourcePaths();

    // 起始状态：进房前先检查本地文件（全局素材，不依赖房间）。
    startupPhase_ = StartupPhase::FileCheck;
    materialCheckRetryAtUs_ = 0;
    materialCheckStatusAtUs_ = 0;
    progressSampleAtUs_ = 0;
    progressSampleBytes_ = 0;
    downloadBytesPerSec_ = 0.0;
    materialCheckDone_ = localLibraryComplete();
    controller_.setAdmissionOpen(materialCheckDone_);

    // 文件通道先用 roomId=0 的全局同步身份连上，同步完成后再进房。
    protocol::AuthBlock syncAuth;
    syncAuth.roomId = 0;
    syncAuth.role = config_.client.role;
    syncAuth.sessionId = protocol::newGuid();
    syncAuth.token = 0;
    fileChannel_.setSession(syncAuth);

    if (materialCheckDone_) {
        startupPhase_ = StartupPhase::InRoom;
        if (!controller_.connect()) {
            fileChannel_.close();
            lastError_ = "client connect failed";
            emit runtimeError(QString::fromStdString(lastError_));
            return false;
        }
        emit materialLibraryStatus(QStringLiteral("启动检查：本地素材齐全，直接进房"));
    } else {
        startupPhase_ = StartupPhase::FileSync;
        if (materials_.manifest().materials.empty()) {
            emit materialLibraryStatus(
                QStringLiteral("本地没有素材文件，正在同步素材库，完成后进房"));
        } else {
            emit materialLibraryStatus(
                QStringLiteral("启动检查：本地素材不完整，正在同步文件，完成后进房"));
        }
    }
    running_ = true;
    lastClockSyncUs_ = 0;
    pumpTimer_.start();
    (void)fileChannel_.open();
    return true;
}

void QtMultimediaPlayerRuntime::stop()
{
    if (!running_) {
        return;
    }
    running_ = false;
    pumpTimer_.stop();
    reconnectTimer_.stop();
    player_.stop();
    fileChannel_.close();
    controller_.disconnect();
}

void QtMultimediaPlayerRuntime::setAutoReconnect(bool on)
{
    if (autoReconnect_ == on) {
        return;
    }
    autoReconnect_ = on;
    if (!on) {
        reconnectTimer_.stop();
    } else if (running_ && controller_.client().state() == sdk::ClientState::Closed) {
        // 打开开关时若当前已断开，立刻进入重连节奏。
        reconnectTimer_.start();
    }
}

bool QtMultimediaPlayerRuntime::sendHostMaterial(const QString& path, QString& error)
{
    if (config_.client.role != protocol::Role::Host) {
        error = QStringLiteral("仅主播端可上传素材");
        return false;
    }
    if (materials_.materialUploading()) {
        error = QStringLiteral("上一个素材仍在上传或等待服务器确认");
        return false;
    }
    const QFileInfo info(path);
    if (!info.isFile()) {
        error = QStringLiteral("素材不存在：%1").arg(path);
        return false;
    }

    uploadMaterialId_ = info.fileName().toUtf8().toStdString();
    std::string uploadError;
    if (!materials_.startUpload(nativePath(info.absoluteFilePath()), uploadMaterialId_,
                                uploadError)) {
        uploadMaterialId_.clear();
        error = QStringLiteral("素材上传失败：%1").arg(utf8(uploadError));
        return false;
    }
    error.clear();
    return true;
}

bool QtMultimediaPlayerRuntime::cancelMaterialUpload()
{
    const QString name = utf8(uploadMaterialId_);
    if (!materials_.cancelUpload()) {
        return false;
    }
    uploadMaterialId_.clear();
    emit materialUploadState(QStringLiteral("已取消上传  %1").arg(name));
    return true;
}

bool QtMultimediaPlayerRuntime::deleteMaterial(const std::string& materialHash)
{
    return config_.client.role == protocol::Role::Host &&
        materials_.deleteMaterial(materialHash);
}

bool QtMultimediaPlayerRuntime::selectMaterial(const std::string& materialHash)
{
    return config_.client.role == protocol::Role::Host &&
        materials_.selectMaterial(materialHash);
}

bool QtMultimediaPlayerRuntime::setVolume(int percent)
{
    volume_ = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
    const bool applied = player_.setVolume(static_cast<std::uint8_t>(volume_));
    emit portVolumeChanged(volume_, muted_);
    reportPortVolume(false);
    return applied;
}

bool QtMultimediaPlayerRuntime::setMuted(bool muted)
{
    muted_ = muted;
    const bool applied = player_.setMuted(muted);
    emit portVolumeChanged(volume_, muted_);
    reportPortVolume(false);
    return applied;
}

void QtMultimediaPlayerRuntime::reportPortVolume(bool force)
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

void QtMultimediaPlayerRuntime::updateHostSourcePaths()
{
    if (config_.client.role != protocol::Role::Host ||
        config_.material.sourceDirectory.empty()) {
        return;
    }
    const QDir sourceDirectory(utf8(config_.material.sourceDirectory));
    const QFileInfoList sourceFiles = sourceDirectory.entryInfoList(QDir::Files, QDir::Name);
    for (const QFileInfo& sourceFile : sourceFiles) {
        materials_.setSourcePath(sourceFile.fileName().toUtf8().toStdString(),
                                 nativePath(sourceFile.absoluteFilePath()));
    }
}

void QtMultimediaPlayerRuntime::onLibraryChanged()
{
    updateHostSourcePaths();
    emit materialLibraryChanged();
}

void QtMultimediaPlayerRuntime::onLibraryStatus(const std::string& message)
{
    emit materialLibraryStatus(utf8(message));
}

void QtMultimediaPlayerRuntime::onUploadProgress(const std::string& materialHash,
                                                 std::uint64_t offset,
                                                 std::uint64_t sizeBytes)
{
    (void)materialHash;
    const QString name = utf8(uploadMaterialId_);
    if (sizeBytes != 0 && offset >= sizeBytes) {
        emit materialUploadState(QStringLiteral("等待服务器确认  %1").arg(name));
        return;
    }
    const int progress = sizeBytes == 0
        ? 0
        : static_cast<int>(static_cast<long double>(offset) * 100.0L / sizeBytes);
    emit materialUploadState(QStringLiteral("上传中 %1%  %2").arg(progress).arg(name));
}

void QtMultimediaPlayerRuntime::onMaterialOperationResult(
    const protocol::MaterialOperationResult& result)
{
    const QString detail = result.message.empty()
        ? QString()
        : QStringLiteral("：%1").arg(utf8(result.message));
    if (result.operation == protocol::MaterialOperation::Upload) {
        if (uploadMaterialId_.empty()) {
            return;
        }
        const QString name = utf8(uploadMaterialId_);
        uploadMaterialId_.clear();
        emit materialUploadState(result.success
                                     ? QStringLiteral("上传完成  %1").arg(name)
                                     : QStringLiteral("上传失败  %1%2").arg(name, detail));
        return;
    }

    const QString name = materialName(materials_, result.materialHash);
    if (result.operation == protocol::MaterialOperation::Delete) {
        emit materialLibraryStatus(result.success
                                       ? QStringLiteral("已删除素材  %1").arg(name)
                                       : QStringLiteral("删除素材失败  %1%2").arg(name, detail));
    } else if (result.operation == protocol::MaterialOperation::Select) {
        emit materialLibraryStatus(result.success
                                       ? QStringLiteral("已选择播放  %1").arg(name)
                                       : QStringLiteral("选择播放失败  %1%2").arg(name, detail));
    }
}

void QtMultimediaPlayerRuntime::onFileChannelMessage(const protocol::Message& message)
{
    if (const auto* data = std::get_if<protocol::MaterialData>(&message)) {
        materials_.onMaterialData(data->materialHash, data->offset, data->last, data->data);
    } else if (const auto* list = std::get_if<protocol::MaterialList>(&message)) {
        materials_.onMaterialList(*list);
    } else if (const auto* changed = std::get_if<protocol::MaterialListChanged>(&message)) {
        materials_.onMaterialListChanged(*changed);
    } else if (const auto* result =
                   std::get_if<protocol::MaterialOperationResult>(&message)) {
        materials_.onMaterialOperationResult(*result);
    } else if (const auto* error = std::get_if<protocol::ErrorReply>(&message)) {
        materials_.onMaterialDataError(error->message);
    }
}

void QtMultimediaPlayerRuntime::onFileChannelState(bool ready)
{
    fileChannelReady_ = ready;
    if (ready) {
        materials_.onClientReady();
    } else {
        materials_.onClientDisconnected();
    }
}

bool QtMultimediaPlayerRuntime::localLibraryComplete()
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
        if (!materials_.lookup(spec, localPath)) {
            return false;
        }
    }
    return true;
}

void QtMultimediaPlayerRuntime::pumpMaterialStartupCheck()
{
    if (materialCheckDone_) {
        return;
    }
    // 同步阶段可能尚未进房：只要求文件通道就绪。
    if (!fileChannelReady_) {
        return;
    }
    const auto views = materials_.materials();
    const protocol::MonoUs now = localNow();
    // 清单已收到但素材库为空：没有可下载文件，提示用户并正常进房。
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
        emit materialLibraryStatus(
            libraryEmpty
                ? QStringLiteral("本地没有素材文件，素材库为空，请先添加/上传素材")
                : QStringLiteral("启动检查完成：%1 项素材全部就绪，可以进房起播")
                      .arg(views.size()));
        const sdk::ClientState state = controller_.client().state();
        if (!controller_.client().isReady() &&
            state != sdk::ClientState::Connecting &&
            state != sdk::ClientState::Handshaking &&
            (joinRetryAtUs_ == 0 || now >= joinRetryAtUs_)) {
            joinRetryAtUs_ = now + 3'000'000;
            (void)controller_.connect();
        }
        return;
    }
    startupPhase_ = StartupPhase::FileSync;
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
        emit materialLibraryStatus(parts.join(QStringLiteral(" · ")));
    }
}

void QtMultimediaPlayerRuntime::tick()
{
    if (!running_) {
        return;
    }
    player_.tick();
    controller_.tick();
    materials_.tick();
    maybeClockSync();
    maybeAutoHostAdvance();
    poll();
}

void QtMultimediaPlayerRuntime::maybeAutoHostAdvance()
{
    if (!autoHostLoop_ || config_.client.role != protocol::Role::Host) {
        return;
    }
    if (!controller_.client().isReady() || !materials_.libraryLoaded()) {
        return;
    }
    const protocol::MonoUs now = steadyNowUs();
    const protocol::PlaybackId playbackId = controller_.playbackId();

    // 轮次变化：新一轮开始，重置片尾检测与本轮起播标记。
    if (playbackId != autoHostRoundPlaybackId_) {
        autoHostRoundPlaybackId_ = playbackId;
        autoHostFinishSent_ = false;
        autoHostFirstPlayUs_ = 0;
        autoHostLastPositionUs_ = 0;
        autoHostPlayAtUs_ = now;
        if (playbackId != 0) {
            emit materialLibraryStatus(QStringLiteral("主播自动轮播"));
        }
    }
    if (playbackId == 0 || autoHostFinishSent_) {
        // 首轮由服务端在主播绑定后自动 Prepare；已上报播完则等下一轮 Prepare。
        return;
    }

    const sdk::PlayerPortStatus status = player_.status();
    const protocol::PositionUs durationUs = status.durationUs;
    const bool playing = status.state == sdk::PlayerPortState::Playing;
    // 片尾：端口停在片尾、或起播目标已越过片长（平板启动晚导致轮次过期）都算播完。
    const bool eosByPosition = durationUs > 0 && status.positionUs >= durationUs - 50'000;
    // 端口在片尾会自行回卷到 0：位置大幅后退同样按 EOS 处理。
    const bool eosByWrap =
        durationUs > 0 && autoHostLastPositionUs_ > durationUs / 2 &&
        status.positionUs + 500'000 < autoHostLastPositionUs_;
    autoHostLastPositionUs_ = status.positionUs;
    if (eosByPosition || eosByWrap) {
        finishAutoHostRound();
        return;
    }
    // 迟迟起不来（轮次已过期、端口拒绝起播等）：结束本轮换下一项，避免原地重试。
    if (autoHostFirstPlayUs_ != 0 && !playing &&
        controller_.phase() != protocol::Phase::Playing &&
        now - autoHostFirstPlayUs_ > 8'000'000) {
        finishAutoHostRound();
        return;
    }

    // 本轮未起播（首轮或新一轮就绪）：平板主播没有播放按钮，素材就绪后主动发 Play。
    if (controller_.prepared() && controller_.phase() != protocol::Phase::Playing &&
        now >= autoHostPlayAtUs_) {
        if (autoHostFirstPlayUs_ == 0) {
            autoHostFirstPlayUs_ = now;
        }
        // 起播被推迟时按 1.5s 节流重试，避免每拍重复下发导致目标位置一路漂移。
        autoHostPlayAtUs_ = now + 1'500'000;
        if (controller_.play()) {
            emit materialLibraryStatus(QStringLiteral("主播自动起播"));
        }
    }
}

void QtMultimediaPlayerRuntime::finishAutoHostRound()
{
    autoHostFinishSent_ = true;
    const bool playing = player_.status().state == sdk::PlayerPortState::Playing;
    if (playing) {
        // 端口在播：停止后的状态迁移由控制层按 PlaybackFinished 上报。
        player_.stop();
    } else {
        // 端口不在播（启动过晚等）不会有状态迁移：直接上报播完，否则服务端等不到下一项。
        protocol::PlaybackFinished finished;
        finished.epoch = controller_.epoch();
        finished.playbackId = controller_.playbackId();
        finished.controlRev = controller_.appliedControlRev();
        finished.finishPositionUs = player_.status().durationUs;
        finished.hostMonoUs = steadyNowUs();
        finished.attempt = 0;
        finished.cause = 0;
        (void)controller_.client().sendPlaybackFinished(finished);
        player_.stop();
    }
    emit materialLibraryStatus(QStringLiteral("主播上报播完，等待下一项"));
}

void QtMultimediaPlayerRuntime::poll()
{
    // 起始状态优先：文件全部就绪后才允许进房/参与轮次。
    pumpMaterialStartupCheck();
    const sdk::ClientState clientState = controller_.client().state();
    if (clientState != lastClientState_) {
        lastClientState_ = clientState;
        emit clientStateChanged(static_cast<int>(clientState));
        if (clientState == sdk::ClientState::Ready) {
            const sdk::PlayerClient& client = controller_.client();
            protocol::AuthBlock auth;
            auth.roomId = client.config().roomId;
            auth.role = client.config().role;
            auth.sessionId = client.sessionId();
            auth.token = client.token();
            fileChannel_.setSession(auth);
            (void)fileChannel_.open();
            // 服务端支持逐端音量时，加入/重连后主动上报一次初始值。
            portVolumeReported_ = false;
            reportPortVolume(true);
        } else if (clientState == sdk::ClientState::Closed) {
            // 控制连接断开/被踢出房间不等于文件通道断线：保留文件通道，
            // 缺文件时仍可向 fileserver 请求下载，重连进房后只更新会话身份。
        }
    }

    // 断线自动重连：连接关闭后按固定间隔重试，直到重新进入 Ready。
    if (running_ && autoReconnect_) {
        if (clientState == sdk::ClientState::Closed) {
            if (!reconnectTimer_.isActive()) {
                reconnectTimer_.start();
            }
        } else if (reconnectTimer_.isActive()) {
            reconnectTimer_.stop();
        }
    }

    const sdk::PlayerPortStatus status = player_.status();
    if (status.state != lastPlayerState_ ||
        status.firstFrameReady != lastFirstFrameReady_ ||
        status.audioAvailable != lastAudioAvailable_ ||
        status.clockQualityOk != lastClockQualityOk_) {
        lastPlayerState_ = status.state;
        lastFirstFrameReady_ = status.firstFrameReady;
        lastAudioAvailable_ = status.audioAvailable;
        lastClockQualityOk_ = status.clockQualityOk;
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
            emit runtimeError(QString::fromStdString(error));
        }
    }

    if (controller_.client().clockSynced()) {
        const std::int64_t offset = controller_.client().clockOffsetUs();
        const std::uint64_t rtt = controller_.client().clockRttUs();
        if (!clockEmitted_ || offset != lastClockOffsetUs_ || rtt != lastClockRttUs_) {
            clockEmitted_ = true;
            lastClockOffsetUs_ = offset;
            lastClockRttUs_ = rtt;
            qInfo() << "A1 clock offsetUs" << offset << "rttUs" << rtt;
            emit clockSynced(static_cast<qint64>(offset),
                             static_cast<quint64>(rtt));
        }
    }
}

void QtMultimediaPlayerRuntime::maybeClockSync()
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

protocol::MonoUs QtMultimediaPlayerRuntime::localNow() const
{
    return steadyNowUs();
}

protocol::MonoUs QtMultimediaPlayerRuntime::hostNow() const
{
    const protocol::MonoUs local = localNow();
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
    const auto magnitude = static_cast<protocol::MonoUs>(-(offset + 1)) + 1;
    return local > magnitude ? local - magnitude : 0;
}

} // namespace syncplayer::player
