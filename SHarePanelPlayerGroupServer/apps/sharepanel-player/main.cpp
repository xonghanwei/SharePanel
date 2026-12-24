// SharePanel player endpoint (primary or replica).
//
// Connects to the upper server with SharePanelClientSdk, follows its dispatch
// to the player group server, and exchanges PlayerCommandEvent /
// PlayerCommandAck as BusinessPayload(PayloadEncoding::Json) on the group
// member plane. The `primary` role is assigned by the group server from the
// group database; replicas use the same executable with different credentials.
#include <QApplication>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QLabel>
#include <QPixmap>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <memory>
#include <string>

#include "SharePanel/Runtime/SoftwareWatchdog.h"
#include "SharePanel/Supervisor/SupervisorControl.h"
#include "config/JsonConfig.h"
#include "player/PlaybackFrameSource.h"
#include "player/PlayerEndpoint.h"

namespace {

volatile sig_atomic_t g_stopRequested = 0;

// Optional visible player window: displays the exact same synchronized frame
// produced by PlaybackFrameSource for the TV wall and status reporting.
class PlayerWindow final : public QWidget {
public:
    PlayerWindow(QString guid, int x, int y, int width, int height)
        : QWidget(nullptr)
        , guid_(std::move(guid))
    {
        setWindowTitle(QStringLiteral("SharePanel 播放器 · %1").arg(guid_));
        setGeometry(x, y, width, height);
        setStyleSheet(QStringLiteral("background:#05070b;color:#dbe6f5;"));
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
        imageLabel_ = new QLabel(this);
        imageLabel_->setAlignment(Qt::AlignCenter);
        imageLabel_->setMinimumSize(1, 1);
        imageLabel_->setStyleSheet(QStringLiteral("background:#05070b;"));
        layout->addWidget(imageLabel_, 1);
        infoLabel_ = new QLabel(this);
        infoLabel_->setStyleSheet(
            QStringLiteral("background:#0d1117;color:#9be0ff;padding:5px 8px;"
                           "font:12px 'Segoe UI';"));
        layout->addWidget(infoLabel_);
    }

    void showFrame(const QImage& image, const QString& info, const QString& role)
    {
        if (!image.isNull()) {
            imageLabel_->setPixmap(QPixmap::fromImage(image).scaled(
                imageLabel_->size(), Qt::KeepAspectRatio,
                Qt::SmoothTransformation));
        }
        infoLabel_->setText(info);
        setWindowTitle(QStringLiteral("SharePanel %1 · %2%3")
            .arg(role.isEmpty() ? QStringLiteral("播放器") : role,
                 guid_,
                 info.isEmpty() ? QString() : QStringLiteral("  |  ") + info));
    }

private:
    QString guid_;
    QLabel* imageLabel_ = nullptr;
    QLabel* infoLabel_ = nullptr;
};

void stopSignalHandler(int)
{
    g_stopRequested = 1;
}

QString envOr(const char* name, const QString& fallback)
{
    const QByteArray value = qgetenv(name);
    return value.isEmpty() ? fallback : QString::fromUtf8(value);
}

QString optionValue(const QCommandLineParser& parser,
                    const char* name,
                    const char* envName,
                    const QString& fallback)
{
    return parser.isSet(name) ? parser.value(name) : envOr(envName, fallback);
}

QString optionValue(const QCommandLineParser& parser,
                    const char* name,
                    const char* envName,
                    const QJsonObject& config,
                    const char* configKey,
                    const QString& fallback)
{
    if (parser.isSet(name)) {
        return parser.value(name);
    }
    const QByteArray env = qgetenv(envName);
    if (!env.isEmpty()) {
        return QString::fromUtf8(env);
    }
    const QJsonValue jsonValue = config.value(QString::fromLatin1(configKey));
    if (!jsonValue.isUndefined() && !jsonValue.isNull()) {
        if (jsonValue.isObject()) {
            return QString::fromUtf8(
                QJsonDocument(jsonValue.toObject()).toJson(QJsonDocument::Compact));
        }
        if (jsonValue.isArray()) {
            return QString::fromUtf8(
                QJsonDocument(jsonValue.toArray()).toJson(QJsonDocument::Compact));
        }
        return jsonValue.toVariant().toString();
    }
    return fallback;
}

} // namespace

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("SharePanel"));
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-player"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));
    std::signal(SIGINT, stopSignalHandler);
    std::signal(SIGTERM, stopSignalHandler);
    sc::supervisor::SupervisorControl::attach(
        app, [](const QString&) { g_stopRequested = 1; });

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("SharePanel synchronized player endpoint"));
    parser.addHelpOption();
    parser.addVersionOption();
    sc::addSoftwareWatchdogOptions(parser);
    parser.addOptions({
        {QStringLiteral("config"),
         QStringLiteral("JSON config file (account/password/guid and connection options); "
                        "prefer SHAREPANEL_PLAYER_CONFIG"),
         QStringLiteral("file")},
        {QStringLiteral("center-host"),
         QStringLiteral("Upper server host"),
         QStringLiteral("host"), QStringLiteral("127.0.0.1")},
        {QStringLiteral("center-port"),
         QStringLiteral("Upper server TCP port"),
         QStringLiteral("port"), QStringLiteral("19020")},
        {QStringLiteral("account"),
         QStringLiteral("Player account on the upper server"),
         QStringLiteral("account")},
        {QStringLiteral("password"),
         QStringLiteral("Player password; prefer SHAREPANEL_PLAYER_PASSWORD"),
         QStringLiteral("password")},
        {QStringLiteral("guid"),
         QStringLiteral("Player GUID"),
         QStringLiteral("guid")},
        {QStringLiteral("name"),
         QStringLiteral("Player display name"),
         QStringLiteral("name")},
        {QStringLiteral("command-on-ready"),
         QStringLiteral("Optional player.command JSON body sent once by the "
                        "primary player after joining the group"),
         QStringLiteral("json")},
        {QStringLiteral("command-delay-ms"),
         QStringLiteral("Delay before sending --command-on-ready"),
         QStringLiteral("ms"), QStringLiteral("0")},
        {QStringLiteral("heartbeat-interval-ms"),
         QStringLiteral("Group server heartbeat interval (0 disables)"),
         QStringLiteral("ms"), QStringLiteral("3000")},
        {QStringLiteral("heartbeat-timeout-ms"),
         QStringLiteral("Group server heartbeat answer timeout"),
         QStringLiteral("ms"), QStringLiteral("2000")},
        {QStringLiteral("reconnect-delay-ms"),
         QStringLiteral("Base reconnect delay"),
         QStringLiteral("ms"), QStringLiteral("1000")},
        {QStringLiteral("status-report-interval-ms"),
         QStringLiteral("Periodic player status report interval (0 disables)"),
         QStringLiteral("ms"), QStringLiteral("2000")},
        {QStringLiteral("unit-id"),
         QStringLiteral("Expected Modbus device address (1..255); "
                        "-1 derives from group id, 0 accepts any"),
         QStringLiteral("id"), QStringLiteral("-1")},
        {QStringLiteral("group-id-base"),
         QStringLiteral("Base for group id -> device address conversion"),
         QStringLiteral("id"), QStringLiteral("1000")},
        {QStringLiteral("media-root"),
         QStringLiteral("Player-local media directory for SDK file transfer"),
         QStringLiteral("dir")},
        {QStringLiteral("no-file-transfer"),
         QStringLiteral("Disable embedded SDK file transfer service")},
        {QStringLiteral("show-window"),
         QStringLiteral("Show a visible Qt window rendering the synchronized video")},
        {QStringLiteral("window-x"),
         QStringLiteral("Visible window X position"),
         QStringLiteral("px"), QStringLiteral("80")},
        {QStringLiteral("window-y"),
         QStringLiteral("Visible window Y position"),
         QStringLiteral("px"), QStringLiteral("80")},
        {QStringLiteral("window-width"),
         QStringLiteral("Visible window width"),
         QStringLiteral("px"), QStringLiteral("960")},
        {QStringLiteral("window-height"),
         QStringLiteral("Visible window height"),
         QStringLiteral("px"), QStringLiteral("600")},
        {QStringLiteral("window-fps"),
         QStringLiteral("Visible window refresh rate"),
         QStringLiteral("fps"), QStringLiteral("25")},
        {QStringLiteral("preview"),
         QStringLiteral("Video frame source: video, screen, status-card or none"),
         QStringLiteral("mode"), QStringLiteral("status-card")},
        {QStringLiteral("video-file"),
         QStringLiteral("Local video file decoded for preview=video"),
         QStringLiteral("path")},
        {QStringLiteral("video-loop"),
         QStringLiteral("Loop the local preview video file")},
        {QStringLiteral("preview-fps"),
         QStringLiteral("Frame report rate (0 disables)"),
         QStringLiteral("fps"), QStringLiteral("2")},
        {QStringLiteral("preview-width"),
         QStringLiteral("Maximum frame width"),
         QStringLiteral("px"), QStringLiteral("640")},
        {QStringLiteral("preview-height"),
         QStringLiteral("Maximum frame height"),
         QStringLiteral("px"), QStringLiteral("360")},
        {QStringLiteral("preview-all-players"),
         QStringLiteral("Report preview frames from replicas as well")},
    });
    parser.process(app);

    QString configPath = optionValue(parser, "config", "SHAREPANEL_PLAYER_CONFIG", {});
    if (configPath.isEmpty()) {
        const QString defaultPath = QCoreApplication::applicationDirPath() +
                                    QStringLiteral("/player.json");
        if (QFileInfo::exists(defaultPath)) {
            configPath = defaultPath;
        }
    }
    QJsonObject config;
    if (!configPath.isEmpty()) {
        const auto loaded = spgs::config::loadJsonObject(configPath.toStdString());
        if (!loaded.ok()) {
            std::fprintf(stderr, "[player] %s\n", loaded.error.c_str());
            return 2;
        }
        config = loaded.object;
    }

    bool ok = false;
    const quint16 centerPort =
        optionValue(parser, "center-port", "SHAREPANEL_PLAYER_CENTER_PORT",
                    config, "centerPort", QStringLiteral("19020")).toUShort(&ok);
    if (!ok || centerPort == 0) {
        std::fprintf(stderr, "[player] invalid --center-port\n");
        return 2;
    }

    spgs::player::PlayerEndpointOptions options;
    options.centerHost = optionValue(parser, "center-host",
                                     "SHAREPANEL_PLAYER_CENTER_HOST",
                                     config, "centerHost",
                                     QStringLiteral("127.0.0.1")).toStdString();
    options.centerPort = centerPort;
    options.account = optionValue(parser, "account", "SHAREPANEL_PLAYER_ACCOUNT",
                                  config, "account", {}).toStdString();
    options.password = optionValue(parser, "password", "SHAREPANEL_PLAYER_PASSWORD",
                                   config, "password", {}).toStdString();
    options.guid = optionValue(parser, "guid", "SHAREPANEL_PLAYER_GUID",
                               config, "guid", {}).toStdString();
    options.name = optionValue(parser, "name", "SHAREPANEL_PLAYER_NAME",
                               config, "name", {}).toStdString();
    if (options.account.empty() || options.password.empty() || options.guid.empty()) {
        std::fprintf(stderr,
                     "[player] account, password and guid are required "
                     "(--config / CLI / env)\n");
        return 2;
    }
    if (options.name.empty()) {
        options.name = options.guid;
    }
    options.heartbeatIntervalMs = optionValue(
        parser, "heartbeat-interval-ms", "SHAREPANEL_PLAYER_HEARTBEAT_INTERVAL_MS",
        config, "heartbeatIntervalMs", QStringLiteral("3000")).toInt();
    options.heartbeatTimeoutMs = optionValue(
        parser, "heartbeat-timeout-ms", "SHAREPANEL_PLAYER_HEARTBEAT_TIMEOUT_MS",
        config, "heartbeatTimeoutMs", QStringLiteral("2000")).toInt();
    options.reconnectDelayMs = optionValue(
        parser, "reconnect-delay-ms", "SHAREPANEL_PLAYER_RECONNECT_DELAY_MS",
        config, "reconnectDelayMs", QStringLiteral("1000")).toInt();
    options.statusReportIntervalMs = optionValue(
        parser, "status-report-interval-ms",
        "SHAREPANEL_PLAYER_STATUS_REPORT_INTERVAL_MS",
        config, "statusReportIntervalMs", QStringLiteral("2000")).toInt();
    options.expectedUnitId = optionValue(
        parser, "unit-id", "SHAREPANEL_PLAYER_UNIT_ID",
        config, "unitId", QStringLiteral("-1")).toInt();
    options.groupIdBase = optionValue(
        parser, "group-id-base", "SHAREPANEL_PLAYER_GROUP_ID_BASE",
        config, "groupIdBase", QStringLiteral("1000")).toUInt();
    options.mediaRoot = optionValue(
        parser, "media-root", "SHAREPANEL_PLAYER_MEDIA_ROOT",
        config, "mediaRoot", {}).toStdString();
    options.fileTransferEnabled = !parser.isSet(QStringLiteral("no-file-transfer"));

    const QString commandOnReady = optionValue(
        parser, "command-on-ready", "SHAREPANEL_PLAYER_COMMAND_ON_READY",
        config, "commandOnReady", {});
    const int commandDelayMs = optionValue(
        parser, "command-delay-ms", "SHAREPANEL_PLAYER_COMMAND_DELAY_MS",
        config, "commandDelayMs", QStringLiteral("0")).toInt();

    bool commandSent = false;
    spgs::player::PlayerEndpoint endpoint(options);
    auto sendPrimaryCommand = [&]() {
        if (commandSent || !endpoint.ready() || !endpoint.primary()) {
            return;
        }
        commandSent = true;
        const QByteArray json = commandOnReady.toUtf8();
        const sc::Bytes wire = spgs::control::PlayerCommandCodec::wrapJson(json);
        std::string sendError;
        const bool sent = endpoint.sendPayload(wire, &sendError);
        std::printf("[player] primary-command sent=%d error=%s\n",
                    sent ? 1 : 0, sendError.c_str());
        std::fflush(stdout);
    };
    endpoint.setStateHandler([&](bool ready, const std::string& error) {
        const auto status = endpoint.connectionStatus();
        const char* failureName =
            status.failure == sc::sdk::GroupServerFailure::Unresponsive
                ? "Unresponsive"
                : (status.failure == sc::sdk::GroupServerFailure::Unreachable
                       ? "Unreachable" : "None");
        std::printf("[player] STATE guid=%s ready=%d group=%u primary=%d "
                    "failure=%s error=%s\n",
                    options.guid.c_str(), ready ? 1 : 0, endpoint.groupId(),
                    endpoint.primary() ? 1 : 0, failureName, error.c_str());
        const auto dispatch = endpoint.dispatchInfo();
        std::printf("[player] DISPATCH guid=%s host=%s port=%u token=%s\n",
                    options.guid.c_str(), dispatch.host.c_str(),
                    static_cast<unsigned>(dispatch.port),
                    dispatch.dispatchToken.c_str());
        std::fflush(stdout);
        if (ready && endpoint.primary() && !commandOnReady.isEmpty()) {
            if (commandDelayMs > 0) {
                QTimer::singleShot(commandDelayMs, &app, sendPrimaryCommand);
            } else {
                sendPrimaryCommand();
            }
        }
    });
    endpoint.setPrimaryStateHandler([&](bool waiting,
                                        const std::string& reason,
                                        const std::string& primaryGuid) {
        std::printf("[player] PRIMARY_WAIT guid=%s waiting=%d primary=%s reason=%s\n",
                    options.guid.c_str(), waiting ? 1 : 0, primaryGuid.c_str(),
                    reason.c_str());
        std::fflush(stdout);
    });
    endpoint.setEventHandler([&](const spgs::player::PlayerPlaybackState& state,
                                 const spgs::control::PlayerCommandEvent& event) {
        std::printf("[player] EVENT guid=%s seq=%llu card=%s action=%s "
                    "epoch=%llu playback=%llu rev=%llu startAt=%lld "
                    "applied=%llu unit=%d avEvent=%d avValue=%d avAction=%d\n",
                    options.guid.c_str(), static_cast<unsigned long long>(event.seq),
                    event.cardId.c_str(), event.action.c_str(),
                    static_cast<unsigned long long>(state.epoch),
                    static_cast<unsigned long long>(state.playbackId),
                    static_cast<unsigned long long>(state.controlRev),
                    static_cast<long long>(state.startAtHostMonoUs),
                    static_cast<unsigned long long>(state.appliedEvents),
                    state.avUnitId, state.avEvent, state.avValue, state.avAction);
        std::fflush(stdout);
    });

    spgs::player::PlaybackFrameSourceOptions previewOptions;
    const QString previewMode = optionValue(
        parser, "preview", "SHAREPANEL_PLAYER_PREVIEW",
        config, "preview", QStringLiteral("status-card")).toLower();
    if (previewMode == QStringLiteral("video") ||
        previewMode == QStringLiteral("media")) {
        previewOptions.mode = spgs::player::PreviewMode::Video;
    } else if (previewMode == QStringLiteral("screen")) {
        previewOptions.mode = spgs::player::PreviewMode::Screen;
    } else if (previewMode == QStringLiteral("none") ||
               previewMode == QStringLiteral("off")) {
        previewOptions.mode = spgs::player::PreviewMode::None;
    } else {
        previewOptions.mode = spgs::player::PreviewMode::StatusCard;
    }
    previewOptions.videoFile = optionValue(
        parser, "video-file", "SHAREPANEL_PLAYER_VIDEO_FILE",
        config, "videoFile", QString()).toStdString();
    previewOptions.mediaRoot = optionValue(
        parser, "media-root", "SHAREPANEL_PLAYER_MEDIA_ROOT",
        config, "mediaRoot", QString()).toStdString();
    if (previewOptions.mediaRoot.empty()) {
        previewOptions.mediaRoot = (QDir(QStandardPaths::writableLocation(
                                            QStandardPaths::AppDataLocation))
                                        .filePath(QStringLiteral("player-media/") +
                                                  QString::fromStdString(options.guid)))
                                       .toStdString();
    }
    previewOptions.videoLoop = parser.isSet(QStringLiteral("video-loop")) ||
        config.value(QStringLiteral("videoLoop")).toBool(true);
    previewOptions.fps = optionValue(
        parser, "preview-fps", "SHAREPANEL_PLAYER_PREVIEW_FPS",
        config, "previewFps", QStringLiteral("2")).toInt();
    previewOptions.maxWidth = optionValue(
        parser, "preview-width", "SHAREPANEL_PLAYER_PREVIEW_WIDTH",
        config, "previewWidth", QStringLiteral("640")).toInt();
    previewOptions.maxHeight = optionValue(
        parser, "preview-height", "SHAREPANEL_PLAYER_PREVIEW_HEIGHT",
        config, "previewHeight", QStringLiteral("360")).toInt();
    previewOptions.primaryOnly =
        !parser.isSet(QStringLiteral("preview-all-players")) &&
        !config.value(QStringLiteral("previewAllPlayers")).toBool();
    spgs::player::PlaybackFrameSource frameSource(previewOptions);
    bool frameReported = false;
    bool frameErrorReported = false;
    QTimer* frameTimer = nullptr;
    if (previewOptions.mode != spgs::player::PreviewMode::None &&
        previewOptions.fps > 0) {
        frameTimer = new QTimer(&app);
        QObject::connect(frameTimer, &QTimer::timeout, &app, [&]() {
            std::string frameError;
            const bool sent = frameSource.reportFrame(
                endpoint, endpoint.playbackState(), &frameError);
            if (sent && !frameReported) {
                frameReported = true;
                std::printf("[player] FRAME guid=%s mode=%s first-frame-sent=1\n",
                            options.guid.c_str(),
                            previewMode.toUtf8().constData());
                std::fflush(stdout);
            } else if (!sent && !frameErrorReported && !frameError.empty()) {
                frameErrorReported = true;
                std::printf("[player] FRAME guid=%s sent=0 error=%s\n",
                            options.guid.c_str(), frameError.c_str());
                std::fflush(stdout);
            }
        });
        frameTimer->start(std::max(100, 1000 / previewOptions.fps));
    }

    const bool showWindow = parser.isSet(QStringLiteral("show-window")) ||
        config.value(QStringLiteral("showWindow")).toBool();
    std::unique_ptr<PlayerWindow> window;
    QTimer* windowTimer = nullptr;
    if (showWindow) {
        const int x = optionValue(
            parser, "window-x", "SHAREPANEL_PLAYER_WINDOW_X",
            config, "windowX", QStringLiteral("80")).toInt();
        const int y = optionValue(
            parser, "window-y", "SHAREPANEL_PLAYER_WINDOW_Y",
            config, "windowY", QStringLiteral("80")).toInt();
        const int width = optionValue(
            parser, "window-width", "SHAREPANEL_PLAYER_WINDOW_WIDTH",
            config, "windowWidth", QStringLiteral("960")).toInt();
        const int height = optionValue(
            parser, "window-height", "SHAREPANEL_PLAYER_WINDOW_HEIGHT",
            config, "windowHeight", QStringLiteral("600")).toInt();
        const int windowFps = optionValue(
            parser, "window-fps", "SHAREPANEL_PLAYER_WINDOW_FPS",
            config, "windowFps", QStringLiteral("25")).toInt();
        window = std::make_unique<PlayerWindow>(
            QString::fromStdString(options.guid),
            x, y, std::max(320, width), std::max(240, height));
        window->show();
        windowTimer = new QTimer(&app);
        QObject::connect(windowTimer, &QTimer::timeout, &app, [&]() {
            const auto state = endpoint.playbackState();
            const QImage frame = frameSource.capture(state);
            const QString material = state.params.value(QStringLiteral("materialId"))
                                         .toString().trimmed();
            const QString info = QStringLiteral("%1 | %2 | %3 | rev=%4")
                .arg(state.playing ? QStringLiteral("播放") : QStringLiteral("待机"))
                .arg(QString::fromStdString(state.action))
                .arg(material.isEmpty() ? QStringLiteral("无素材") : material)
                .arg(state.controlRev);
            const QString role = state.primaryGuid == options.guid
                ? QStringLiteral("主播") : QStringLiteral("分播");
            window->showFrame(frame, info, role);
        });
        windowTimer->start(std::max(20, 1000 / std::max(1, windowFps)));
        std::printf("[player] WINDOW guid=%s visible=1 geometry=%d,%d,%dx%d fps=%d\n",
                    options.guid.c_str(), x, y, width, height, windowFps);
        std::fflush(stdout);
    }

    endpoint.start();

    auto* stopTimer = new QTimer(&app);
    QObject::connect(stopTimer, &QTimer::timeout, &app, [&]() {
        if (g_stopRequested == 0) {
            return;
        }
        g_stopRequested = 0;
        stopTimer->stop();
        if (frameTimer) {
            frameTimer->stop();
        }
        if (windowTimer) {
            windowTimer->stop();
        }
        endpoint.stop();
        app.exit(0);
    });
    stopTimer->start(100);

    const QString playerName = QString::fromUtf8(qgetenv("SHAREPANEL_SUPERVISOR_PROCESS"));
    auto watchdog = sc::startSoftwareWatchdog(
        parser, playerName.isEmpty() ? QStringLiteral("播放器") : playerName, &app);
    return app.exec();
}
