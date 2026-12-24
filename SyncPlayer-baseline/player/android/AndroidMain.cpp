// [SYNCPLAYER v2-gpu] 修改文件：版本标记 + GPU/抓帧配置解析。
// 原始版本见 SyncPlayer-baseline/player/android/AndroidMain.cpp。
#include <QApplication>
#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QLabel>
#include <QPixmap>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QTextStream>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <cstdio>
#include <chrono>
#include <memory>

#include <QDebug>
#include <QtAndroidExtras/QAndroidJniEnvironment>
#include <QtAndroidExtras/QAndroidJniObject>
#include <QtAndroidExtras/QtAndroid>

#include "AndroidPlayerWindow.h"
#include "RoomSelectionDialog.h"
#include "syncplayer/player/QtMultimediaPlayerPort.h"
#include "syncplayer/player/QtMultimediaPlayerRuntime.h"
#include "syncplayer/player/SyncPlayerVersion.h"
#include "syncplayer/protocol/Discovery.h"
#include "syncplayer/sdk/ServerDiscovery.h"

using namespace syncplayer;
using namespace syncplayer::player;
using namespace syncplayer::protocol;

namespace {

protocol::MonoUs steadyNowUs()
{
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

// 首次运行生成默认 player.ini；可用 SP_CONFIG 指定其他路径。
QString ensureConfigFile(const QString& appData)
{
    const QString overridePath = qEnvironmentVariable("SP_CONFIG");
    const QString path = overridePath.isEmpty()
        ? appData + QStringLiteral("/player.ini")
        : overridePath;
    if (QFile::exists(path)) {
        return path;
    }
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        qWarning() << "cannot create config file" << path;
        return path;
    }
    QTextStream out(&file);
    out << "; SyncPlayer Android 配置（修改后重启应用生效）\n"
           "[player]\n"
           "role=replica\n"
           "serverHost=192.168.1.23\n"
           "serverPort=19100\n"
           "serverPort2=19101\n"
           "; 服务端文件通道实际监听 9631（9600 被占用后顺移）\n"
           "filePort=9631\n"
           "; 启动时通过 UDP 49100 广播自动发现服务器；false=只用上面的地址\n"
           "discover=false\n"
           "roomId=1\n"
           "mac=android-replica-01\n"
           "name=android-replica-01\n"
           "; 断线自动重连（服务器重启后自动恢复）\n"
           "autoReconnect=true\n"
           "; 素材源目录，留空使用系统 Movies 目录\n"
           "materialDir=\n"
           "; 素材缓存目录，留空使用应用数据目录/materials\n"
           "cacheDir=\n"
           "; 抓帧最大宽度（0=原始分辨率，越大越慢）；4K 建议 960~1280\n"
           "grabMaxWidth=1280\n"
           "; 抓帧最大帧率（降低可减少 FBO 读回次数）\n"
           "maxFps=60\n"
           "; GPU 直绘：true=GL 纹理直绘；false=抓帧回 QImage（诊断用）\n"
           "gpuVideoOutput=true\n"
           "; 渲染策略：auto/glwidget/glwindow/native-surface/grab\n"
           "; 详见 ANALYSIS-HARDWARE.md 方案矩阵。运行时切换，无需重编译。\n"
           "videoStrategy=auto\n";
    file.close();
    return path;
}

bool selfTestRequested(const QString& appData)
{
    return QFile::exists(appData + QStringLiteral("/selftest"));
}

struct LogListener final : sdk::IPlayerPortListener {
    void onPlayerError(const std::string& message) override
    {
        qCritical() << "selftest error" << QString::fromStdString(message);
    }
};

int runMediaPlayerSelfTest(const QString& appData)
{
    QFile mediaFile(appData + QStringLiteral("/selftest-media"));
    QString path;
    if (mediaFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        path = QString::fromUtf8(mediaFile.readAll()).trimmed();
    }
    if (path.isEmpty()) {
        qCritical() << "mediaplayer selftest no media path";
        return 1;
    }
    qInfo() << "mediaplayer selftest" << path;

    QWidget window;
    window.setStyleSheet(QStringLiteral("background: black;"));
    window.showFullScreen();

    QAndroidJniObject activity = QtAndroid::androidActivity();
    QAndroidJniObject decor = activity.callObjectMethod(
        "getWindow", "()Landroid/view/Window;").callObjectMethod(
            "getDecorView", "()Landroid/view/View;");
    QAndroidJniObject surfaceView;
    QAndroidJniObject holder;
    QtAndroid::runOnAndroidThreadSync([&decor, &surfaceView, &holder] {
        surfaceView = QAndroidJniObject("android/view/SurfaceView",
                                        "(Landroid/content/Context;)V",
                                        QtAndroid::androidActivity().object());
        holder = surfaceView.callObjectMethod(
            "getHolder", "()Landroid/view/SurfaceHolder;");
        if (holder.isValid()) {
            holder.callMethod<void>("setZOrderOnTop", "(Z)V", true);
        }
        QAndroidJniObject params("android/widget/FrameLayout$LayoutParams", "(II)V",
                                 1920, 1080);
        decor.callMethod<void>("addView",
                               "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V",
                               surfaceView.object(), params.object());
    });
    if (!holder.isValid()) {
        qCritical() << "mediaplayer selftest no SurfaceHolder";
        return 1;
    }

    const QAndroidJniObject surface = holder.callObjectMethod(
        "getSurface", "()Landroid/view/Surface;");
    QAndroidJniObject mediaPlayer("android/media/MediaPlayer");
    mediaPlayer.callMethod<void>("setDataSource", "(Ljava/lang/String;)V",
                                  QAndroidJniObject::fromString(path).object());
    mediaPlayer.callMethod<void>("setSurface", "(Landroid/view/Surface;)V",
                                  surface.object());
    mediaPlayer.callMethod<void>("prepare", "()V");
    QAndroidJniEnvironment jniEnv;
    JNIEnv* jni = static_cast<JNIEnv*>(jniEnv);
    if (jni != nullptr && jni->ExceptionCheck()) {
        qCritical() << "mediaplayer prepare failed for" << path;
        jni->ExceptionDescribe();
        jni->ExceptionClear();
        return 1;
    }
    const jint duration = mediaPlayer.callMethod<jint>("getDuration", "()I");
    const jint videoWidth = mediaPlayer.callMethod<jint>("getVideoWidth", "()I");
    const jint videoHeight = mediaPlayer.callMethod<jint>("getVideoHeight", "()I");
    qInfo() << "mediaplayer prepared duration" << duration
            << "video" << videoWidth << videoHeight;
    mediaPlayer.callMethod<void>("start", "()V");

    QTimer timer;
    timer.setInterval(1000);
    int ticks = 0;
    QObject::connect(&timer, &QTimer::timeout, [&mediaPlayer, &ticks] {
        const jint pos = mediaPlayer.callMethod<jint>("getCurrentPosition", "()I");
        qInfo() << "mediaplayer position" << pos << "tick" << ++ticks;
    });
    timer.start();
    return QApplication::exec();
}

int runSelfTest(const QString& appData, const QString& cacheDirectory,
                const QtMultimediaPlayerConfig& baseConfig)
{
    // selftest-media 文件内容可指定本地素材（例如缓存中的 4K 文件），
    // selftest-gpu 文件存在时使用 GPU 直绘后端，否则沿用 QImage 抓帧诊断。
    QString overrideMedia;
    QFile mediaFile(appData + QStringLiteral("/selftest-media"));
    if (mediaFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        overrideMedia = QString::fromUtf8(mediaFile.readAll()).trimmed();
    }
    const bool gpuSelfTest = QFile::exists(appData + QStringLiteral("/selftest-gpu"));
    // A1 自测：使用 NativeSurface 策略，硬解失败后自动回退 FFmpeg 软解。
    const bool nativeSelfTest =
        QFile::exists(appData + QStringLiteral("/selftest-native"));
    QString target = overrideMedia;
    if (target.isEmpty()) {
        target = cacheDirectory + QStringLiteral("/qtmm_fixture.mp4");
        QFile::remove(target);
        if (!QFile::copy(QStringLiteral("assets:/qtmm_fixture.mp4"), target)) {
            qCritical() << "selftest asset copy failed" << target;
            return 1;
        }
    }
    qInfo() << "selftest media" << target << "gpu" << gpuSelfTest
            << "native" << nativeSelfTest;

    QWidget window;
    if (nativeSelfTest) {
        // A1：MediaCodec 的 SurfaceView 在 Qt 窗口下层，Qt 窗口必须在视频区
        // 保持透明，否则会把原生画面盖成黑色。
        window.setAttribute(Qt::WA_TranslucentBackground, true);
        window.setStyleSheet(QStringLiteral("background: transparent; color: white;"));
    } else {
        window.setStyleSheet(QStringLiteral("background: black; color: white;"));
    }
    auto* layout = new QVBoxLayout(&window);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* label = new QLabel(QStringLiteral("selftest"), &window);
    label->setStyleSheet(nativeSelfTest
                             ? QStringLiteral("padding: 6px; background: transparent;")
                             : QStringLiteral("padding: 6px;"));
    layout->addWidget(label);
    auto* videoLabel = new QLabel(&window);
    videoLabel->setAlignment(Qt::AlignCenter);
    videoLabel->setMinimumSize(320, 240);
    layout->addWidget(videoLabel, 1);

    QtMultimediaPlayerConfig portConfig = baseConfig;
    portConfig.gpuVideoOutput = gpuSelfTest;
    if (nativeSelfTest) {
        // A1：走与生产一致的 NativeSurface 策略，4K 硬解失败时由
        // QtMultimediaPlayerPort 自动回退到 FFmpeg 软解。
        portConfig.videoStrategy = VideoOutputStrategy::NativeSurface;
    } else {
        portConfig.videoStrategy = gpuSelfTest ? baseConfig.videoStrategy
                                              : VideoOutputStrategy::Grab;
    }
    QtMultimediaPlayerPort port([] { return steadyNowUs(); },
                                [] { return steadyNowUs(); },
                                portConfig);
    LogListener listener;
    port.setListener(&listener);

    QWidget* gpuWidget = (!nativeSelfTest && gpuSelfTest) ? port.videoWidget() : nullptr;
    if (gpuWidget != nullptr) {
        videoLabel->hide();
        gpuWidget->setParent(&window);
        layout->addWidget(gpuWidget, 1);
    }

    int frameCount = 0;
    if (!gpuSelfTest) {
        port.setFrameCallback([&](const QImage& image) {
            if (frameCount == 0) {
                qInfo() << "selftest first frame" << image.width() << image.height();
            }
            ++frameCount;
            videoLabel->setPixmap(QPixmap::fromImage(image).scaled(
                videoLabel->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
        });
    }

    QTimer timer;
    timer.setInterval(10);
    sdk::PlayerPortState lastState = sdk::PlayerPortState::Idle;
    bool startRequested = false;
    bool playingLogged = false;
    bool seekIssued = false;
    protocol::PositionUs exactSeekTargetUs = -1;
    const QString seekMarker = appData + QStringLiteral("/selftest-seek");
    QFile seekMarkerFile(seekMarker);
    if (seekMarkerFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        exactSeekTargetUs = QString::fromUtf8(seekMarkerFile.readAll())
                                .trimmed().toLongLong();
        seekMarkerFile.close();
        QFile::remove(seekMarker);
        qInfo() << "selftest exact seek target" << exactSeekTargetUs;
    }
    protocol::MonoUs lastReportUs = 0;
    QObject::connect(&timer, &QTimer::timeout, [&] {
        port.tick();
        const sdk::PlayerPortStatus status = port.status();
        label->setText(QStringLiteral("selftest state=%1 pos=%2ms frames=%3")
                           .arg(static_cast<int>(status.state))
                           .arg(status.positionUs / 1000)
                           .arg(frameCount));
        if (status.state != lastState) {
            lastState = status.state;
            qInfo() << "selftest player state" << static_cast<int>(status.state)
                    << "pos" << status.positionUs;
        }
        if (status.state == sdk::PlayerPortState::Ready && !startRequested) {
            startRequested = port.start(0, 0);
            qInfo() << "selftest start" << startRequested;
        }
        if (status.state == sdk::PlayerPortState::Playing && !playingLogged) {
            playingLogged = true;
            qInfo() << "selftest playing pos" << status.positionUs;
        }
        if (exactSeekTargetUs >= 0 && !seekIssued &&
            status.state == sdk::PlayerPortState::Playing &&
            status.positionUs > 500'000) {
            seekIssued = port.seekExact(exactSeekTargetUs);
            qInfo() << "selftest seekExact" << exactSeekTargetUs << seekIssued;
        }
        const protocol::MonoUs now = steadyNowUs();
        if (status.state == sdk::PlayerPortState::Playing &&
            (lastReportUs == 0 || now - lastReportUs > 1'000'000)) {
            lastReportUs = now;
            qInfo() << "selftest progress pos" << status.positionUs
                    << "frames" << frameCount
                    << "presented" << status.presentedFrames;
        }
    });
    timer.start();

    QFile::remove(appData + QStringLiteral("/selftest"));
    const bool prepared = port.prepare(target.toStdString(), 0);
    if (!prepared) {
        qCritical() << "selftest prepare failed";
        return 1;
    }

    window.resize(1280, 720);
    window.showFullScreen();
    return QApplication::exec();
}

} // namespace


int main(int argc, char** argv)
{
    QApplication application(argc, argv);
    QApplication::setApplicationName(QStringLiteral("SyncPlayer"));
    QApplication::setOrganizationName(QStringLiteral("SyncPlayer"));
    QApplication::setApplicationVersion(QStringLiteral(SYNCPLAYER_BUILD_TAG));
    qInfo() << "SyncPlayer build" << SYNCPLAYER_BUILD_TAG
            << "(independent copy, original project untouched)";

    QtMultimediaPlayerRuntimeConfig config;
    const QString appData =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    const QString configPath = ensureConfigFile(appData);
    QSettings ini(configPath, QSettings::IniFormat);
    qInfo() << "config file" << configPath;

    // 读取顺序：环境变量 > ini > 内置默认值。
    const auto resolveText = [&](const char* key, const char* envName,
                                 const QString& fallback) {
        const QString envValue = qEnvironmentVariable(envName);
        if (!envValue.isEmpty()) {
            return envValue;
        }
        const QString fileValue = ini.value(QString::fromLatin1(key)).toString();
        return fileValue.isEmpty() ? fallback : fileValue;
    };
    const auto resolveInt = [&](const char* key, const char* envName, int fallback) {
        const QString text = resolveText(key, envName, QString());
        if (text.isEmpty()) {
            return fallback;
        }
        bool ok = false;
        const int value = text.toInt(&ok);
        return ok ? value : fallback;
    };

    const int roomValue = resolveInt("player/roomId", "SP_ROOM", 0);
    config.client.roomId = static_cast<RoomId>(roomValue < 0 ? 0 : roomValue);
    const QString role =
        resolveText("player/role", "SP_ROLE", QStringLiteral("replica")).toLower();
    config.client.role = role == QStringLiteral("host") ? Role::Host : Role::Replica;
    const QString mac =
        resolveText("player/mac", "SP_MAC", QStringLiteral("android-replica"));
    config.client.mac = mac.toStdString();
    config.client.name =
        resolveText("player/name", "SP_NAME", mac).toStdString();
    config.serverHost =
        resolveText("player/serverHost", "SP_SERVER_HOST", QStringLiteral("10.0.2.2"))
            .toStdString();
    config.serverPort = static_cast<std::uint16_t>(
        resolveInt("player/serverPort", "SP_SERVER_PORT", 19100));
    // 备用控制端口：缺省时跟随主端口 +1，与桌面端规则一致。
    const int backupPort = resolveInt(
        "player/serverPort2", "SP_SERVER_PORT2",
        config.serverPort < 65535 ? static_cast<int>(config.serverPort) + 1 : 0);
    config.serverBackupPort = static_cast<std::uint16_t>(
        backupPort == static_cast<int>(config.serverPort) ? 0 : backupPort);
    const QString autoReconnectText = resolveText(
        "player/autoReconnect", "SP_AUTO_RECONNECT", QStringLiteral("true"));
    const bool autoReconnect =
        autoReconnectText.compare(QStringLiteral("false"), Qt::CaseInsensitive) != 0 &&
        autoReconnectText != QStringLiteral("0");
    config.filePort = static_cast<std::uint16_t>(
        resolveInt("player/filePort", "SP_FILE_PORT", 9600));

    // 抓帧性能参数：写入环境变量供 QtMultimediaPlayerPort 读取。
    {
        const int grabWidth = resolveInt("player/grabMaxWidth",
                                         "SYNC_ANDROID_GRAB_MAX_W", 1280);
        config.player.grabMaxWidth = grabWidth;
        qputenv("SYNC_ANDROID_GRAB_MAX_W", QByteArray::number(grabWidth));
        const int maxFps = resolveInt("player/maxFps",
                                      "SYNC_ANDROID_MAX_FPS", 60);
        config.player.maxFps = maxFps;
        qputenv("SYNC_ANDROID_MAX_FPS", QByteArray::number(maxFps));
    }
    {
        const QString gpuText = resolveText("player/gpuVideoOutput",
                                            "SP_GPU_VIDEO", QStringLiteral("true"))
                                    .trimmed().toLower();
        const bool gpu = !(gpuText == QLatin1String("0") ||
                           gpuText == QLatin1String("false") ||
                           gpuText == QLatin1String("no") ||
                           gpuText == QLatin1String("off"));
        config.player.gpuVideoOutput = gpu;
        const QString strategyText = resolveText(
            "player/videoStrategy", "SP_VIDEO_STRATEGY", QStringLiteral("auto"))
                .trimmed().toLower();
        if (strategyText == QLatin1String("glwidget")) {
            config.player.videoStrategy = VideoOutputStrategy::GlWidget;
        } else if (strategyText == QLatin1String("glwindow")) {
            config.player.videoStrategy = VideoOutputStrategy::GlWindow;
        } else if (strategyText == QLatin1String("native-surface") ||
                   strategyText == QLatin1String("nativesurface")) {
            config.player.videoStrategy = VideoOutputStrategy::NativeSurface;
        } else if (strategyText == QLatin1String("grab")) {
            config.player.videoStrategy = VideoOutputStrategy::Grab;
        } else {
            config.player.videoStrategy = VideoOutputStrategy::Auto;
        }
        qInfo() << "video output" << (gpu ? "gpu" : "grab")
                << "strategy" << videoOutputStrategyName(config.player.videoStrategy);
    }

    // UDP 广播发现：移动端跨网段/换机时无需手改服务器地址。
    const QString discoverText = resolveText(
        "player/discover", "SP_DISCOVERY", QStringLiteral("true")).trimmed().toLower();
    const bool discoverEnabled =
        !(discoverText == QLatin1String("0") || discoverText == QLatin1String("false") ||
          discoverText == QLatin1String("no") || discoverText == QLatin1String("off"));
    if (discoverEnabled) {
        sdk::DiscoveredServer discovered;
        if (sdk::discoverServer(protocol::kDiscoveryPort, 700, role, mac,
                                &discovered)) {
            config.serverHost = discovered.host.toStdString();
            config.serverPort = discovered.controlPort;
            config.serverBackupPort = discovered.backupPort;
            if (discovered.filePort != 0) {
                config.filePort = discovered.filePort;
            }
            if (discovered.httpPort != 0) {
                config.serverHttpPort = discovered.httpPort;
            }
            qInfo() << "UDP discovery" << discovered.host << discovered.controlPort
                    << discovered.filePort << discovered.httpPort << discovered.name;
        } else {
            qInfo() << "UDP discovery no reply, use configured server"
                    << QString::fromStdString(config.serverHost) << config.serverPort;
        }
    }

    QString sourceDirectory = resolveText("player/materialDir", "SP_MATERIAL_DIR", QString());
    if (sourceDirectory.isEmpty()) {
        sourceDirectory =
            QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    }
    if (sourceDirectory.isEmpty()) {
        sourceDirectory =
            QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    }
    QString cacheDirectory = resolveText("player/cacheDir", "SP_CACHE_DIR", QString());
    if (cacheDirectory.isEmpty()) {
        cacheDirectory = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    }
    if (cacheDirectory.isEmpty()) {
        cacheDirectory = sourceDirectory;
    }
    cacheDirectory += QStringLiteral("/materials");
    if (qEnvironmentVariable("SP_CACHE_DIR").isEmpty() &&
        ini.value(QStringLiteral("player/cacheDir")).toString().isEmpty()) {
        cacheDirectory += config.client.role == Role::Host
            ? QStringLiteral("/host")
            : QStringLiteral("/replica");
    }

    QDir().mkpath(sourceDirectory);
    QDir().mkpath(cacheDirectory);

    config.material.sourceDirectory = sourceDirectory.toStdString();
    config.material.cacheDirectory = cacheDirectory.toStdString();
    config.pumpIntervalMs = 10;

    qInfo() << "server" << QString::fromStdString(config.serverHost)
            << config.serverPort << config.serverBackupPort << "room"
            << (config.client.roomId == kAutoRoomId
                    ? QStringLiteral("auto")
                    : QString::number(config.client.roomId))
            << "role"
            << (config.client.role == Role::Host ? "host" : "replica")
            << "mac" << QString::fromStdString(config.client.mac)
            << "reconnect" << autoReconnect;

    const QString mediaPlayerMarker = appData + QStringLiteral("/selftest-mediaplayer");
    if (QFile::exists(mediaPlayerMarker)) {
        QFile::remove(mediaPlayerMarker);
        return runMediaPlayerSelfTest(appData);
    }
    if (selfTestRequested(appData)) {
        return runSelfTest(appData, cacheDirectory, config.player);
    }

    // 未通过环境变量固定房间时，启动前弹出房间选择界面；3 秒无操作则自动进入配置房间。
    if (qEnvironmentVariable("SP_ROOM").isEmpty()) {
        const RoomId configuredRoom = config.client.roomId;
        const bool configuredHost = config.client.role == Role::Host;
        RoomSelectionDialog dialog(configuredRoom, configuredHost);
        // 留出勾选“作为主播进入”的时间；无操作则自动按当前配置入房。
        QTimer::singleShot(8000, &dialog, &QDialog::accept);
        if (dialog.exec() != QDialog::Accepted) {
            return 0;
        }
        config.client.roomId = dialog.selectedRoom();
        if (config.client.roomId != configuredRoom) {
            ini.setValue(QStringLiteral("player/roomId"),
                         static_cast<qulonglong>(config.client.roomId));
            ini.sync();
        }
        // 角色在入房界面勾选：勾选为主播，不勾选为分播，并记忆到配置。
        if (dialog.selectedHost() != configuredHost) {
            config.client.role = dialog.selectedHost() ? Role::Host : Role::Replica;
            ini.setValue(QStringLiteral("player/role"),
                         dialog.selectedHost() ? QStringLiteral("host")
                                               : QStringLiteral("replica"));
            ini.sync();
        }
        qInfo() << "room selected" << config.client.roomId
                << "role" << (config.client.role == Role::Host ? "host" : "replica");
    }

    QtMultimediaPlayerRuntime runtime(config);
    runtime.setAutoReconnect(autoReconnect);
    // 平板当主播时没有完整操作界面：连上后自动选片并按素材顺序循环播放。
    if (config.client.role == Role::Host) {
        runtime.setAutoHostLoop(true);
    }
    QObject::connect(&runtime, &QtMultimediaPlayerRuntime::clientStateChanged,
                     [](int state) {
                         qInfo() << "client state" << state;
                     });
    QObject::connect(&runtime, &QtMultimediaPlayerRuntime::playbackStateChanged,
                     [](int state, qint64 positionUs, bool firstFrame, bool audio,
                        bool clock) {
                         qInfo() << "player state" << state << "pos" << positionUs
                                 << "firstFrame" << firstFrame << "audio" << audio
                                 << "clock" << clock;
                     });
    QObject::connect(&runtime, &QtMultimediaPlayerRuntime::runtimeError,
                     [](const QString& message) {
                         qWarning() << "runtime error" << message;
                     });
    QObject::connect(&runtime, &QtMultimediaPlayerRuntime::materialLibraryStatus,
                     [](const QString& message) {
                         qInfo() << "material status" << message;
                     });
    qInfo() << "file port" << config.filePort
            << "cache" << QString::fromStdString(config.material.cacheDirectory);

    AndroidPlayerWindow window(runtime);
    window.resize(1280, 720);
    window.showFullScreen();

    if (!runtime.start()) {
        qWarning() << "runtime start failed";
    }

    return application.exec();
}
