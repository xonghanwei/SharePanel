#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHostAddress>
#include <QHostInfo>
#include <QMessageBox>
#include <QSettings>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <QSysInfo>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <string>

#include "syncplayer/log/Log.h"
#include "syncplayer/log/ThemeManager.h"
#include "syncplayer/player/PlayerRuntime.h"
#include "syncplayer/player/PlayerWindow.h"
#include "syncplayer/player/media/IVideoDecoder.h"
#include "syncplayer/protocol/Discovery.h"
#include "syncplayer/sdk/FeatureGates.h"
#include "syncplayer/sdk/SdkLog.h"
#include "syncplayer/sdk/ServerDiscovery.h"
#if defined(SP_ENABLE_SHAREPANEL_AV)
#  include "sp_sharepanel/SharePanelPlayerBridge.h"
#  include "syncplayer/transport/MonoClock.h"
#endif

using namespace syncplayer;
using namespace syncplayer::player;

namespace {

// 启动耗时定位：写入系统临时目录下的 syncplayer-startup-<pid>.log（每次启动覆盖）。
void startupTrace(const char* phase)
{
    static const auto start = std::chrono::steady_clock::now();
    static bool first = true;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    const std::string path =
        (QDir::tempPath() +
         QStringLiteral("/syncplayer-startup-%1.log").arg(QCoreApplication::applicationPid()))
            .toStdString();
    std::ofstream out(path, first ? std::ios::trunc : std::ios::app);
    first = false;
    out << elapsed << "ms\t" << phase << "\n";
}

QString defaultMac()
{
    const QByteArray uniqueId = QSysInfo::machineUniqueId();
    if (!uniqueId.isEmpty()) {
        // Windows 的 machineUniqueId 可能是 GUID 文本，转 hex 后会超过协议上限。
        QString mac = QString::fromLatin1(uniqueId.toHex());
        if (mac.size() > static_cast<int>(protocol::kMaxMacBytes)) {
            mac.truncate(static_cast<int>(protocol::kMaxMacBytes));
        }
        return mac;
    }
    const QString hostName = QHostInfo::localHostName();
    return hostName.isEmpty() ? QStringLiteral("syncplayer") : hostName;
}

QString defaultCacheDirectory()
{
    QString cache = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (cache.isEmpty()) {
        cache = QDir::tempPath() + QStringLiteral("/syncplayer");
    }
    return cache + QStringLiteral("/materials");
}

bool parseInt(const QString& text, std::uint64_t& value)
{
    bool ok = false;
    value = text.toULongLong(&ok);
    return ok;
}

} // namespace

int main(int argc, char** argv)
{
#if defined(Q_OS_LINUX)
    // RK3576/Mali 只提供 GLES：必须在 QApplication 之前设置默认表面格式，
    // 否则 Qt 会按桌面 GL 申请上下文，导致 QOpenGLWidget 创建失败。
    QSurfaceFormat glFormat;
    glFormat.setRenderableType(QSurfaceFormat::OpenGLES);
    glFormat.setVersion(2, 0);
    glFormat.setProfile(QSurfaceFormat::NoProfile);
    glFormat.setDepthBufferSize(0);
    glFormat.setStencilBufferSize(0);
    QSurfaceFormat::setDefaultFormat(glFormat);
#endif
    startupTrace("main-enter");
    QApplication application(argc, argv);
    startupTrace("qapplication-ready");
    QApplication::setApplicationName(QStringLiteral("SyncPlayer"));
    QApplication::setOrganizationName(QStringLiteral("SyncPlayer"));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("SyncPlayer 同步播放客户端：连接房间并播放 Host 下发的素材"));
    parser.addHelpOption();
    parser.addVersionOption();

    const QCommandLineOption serverHostOption(
        QStringList{QStringLiteral("H"), QStringLiteral("server-host")},
        QStringLiteral("服务器地址"), QStringLiteral("host"),
        qEnvironmentVariable("SP_SERVER_HOST", QStringLiteral("127.0.0.1")));
    const QCommandLineOption serverPortOption(
        QStringList{QStringLiteral("P"), QStringLiteral("server-port")},
        QStringLiteral("服务器端口"), QStringLiteral("port"),
        qEnvironmentVariable("SP_SERVER_PORT", QStringLiteral("19100")));
    const QCommandLineOption serverBackupPortOption(
        QStringList{QStringLiteral("server-port2")},
        QStringLiteral("备用服务器端口"), QStringLiteral("port"),
        qEnvironmentVariable("SP_SERVER_PORT2", QString()));
    const QCommandLineOption filePortOption(
        QStringList{QStringLiteral("file-port")},
        QStringLiteral("素材文件通道端口"), QStringLiteral("port"),
        qEnvironmentVariable("SP_FILE_PORT", QStringLiteral("9900")));
    // 启动时先广播发现服务器；显式指定 --server-host/--server-port 时自动跳过。
    const QCommandLineOption noDiscoverOption(
        QStringLiteral("no-discover"),
        QStringLiteral("禁用 UDP 服务发现（默认开启）"));
    // 角色专用程序（sp_host_ui.exe / sp_replica_ui.exe）内置默认角色。
#if defined(SYNC_PLAYER_DEFAULT_ROLE_HOST)
    const QString defaultRole = QStringLiteral("host");
#else
    const QString defaultRole = QStringLiteral("replica");
#endif

    const QCommandLineOption roomOption(
        QStringList{QStringLiteral("r"), QStringLiteral("room")},
        QStringLiteral("房间号（0=自动加入空闲房间）"), QStringLiteral("room"),
        qEnvironmentVariable("SP_ROOM_ID", QStringLiteral("0")));
    const QCommandLineOption roleOption(
        QStringList{QStringLiteral("R"), QStringLiteral("role")},
        QStringLiteral("角色：host 或 replica"), QStringLiteral("role"),
        qEnvironmentVariable("SP_ROLE", defaultRole));
    const QCommandLineOption macOption(
        QStringList{QStringLiteral("m"), QStringLiteral("mac")},
        QStringLiteral("稳定设备标识（用于 Resume）"), QStringLiteral("mac"),
        qEnvironmentVariable("SP_MAC", defaultMac()));
    const QCommandLineOption nameOption(
        QStringList{QStringLiteral("n"), QStringLiteral("name")},
        QStringLiteral("显示名称"), QStringLiteral("name"),
        qEnvironmentVariable("SP_NAME", QHostInfo::localHostName()));
    const QCommandLineOption materialDirOption(
        QStringList{QStringLiteral("d"), QStringLiteral("material-dir")},
        QStringLiteral("素材源目录"), QStringLiteral("dir"),
        qEnvironmentVariable("SP_MATERIAL_DIR", QDir::currentPath()));
    const QCommandLineOption cacheDirOption(
        QStringList{QStringLiteral("c"), QStringLiteral("cache-dir")},
        QStringLiteral("素材缓存目录"), QStringLiteral("dir"),
        qEnvironmentVariable("SP_CACHE_DIR", defaultCacheDirectory()));
    const QCommandLineOption tokenOption(
        QStringList{QStringLiteral("token")},
        QStringLiteral("上次会话 token（Resume）"), QStringLiteral("token"));
    const QCommandLineOption epochOption(
        QStringList{QStringLiteral("epoch")},
        QStringLiteral("上次会话 epoch（Resume）"), QStringLiteral("epoch"));
    const QCommandLineOption controlRevOption(
        QStringList{QStringLiteral("last-control-rev")},
        QStringLiteral("上次已应用 controlRev（Resume）"), QStringLiteral("rev"));
    const QCommandLineOption configOption(
        QStringList{QStringLiteral("f"), QStringLiteral("config")},
        QStringLiteral("配置文件路径（默认 <程序目录>/player.ini）"),
        QStringLiteral("file"));
    // 同机多实例：>1 时自动派生唯一 mac/名称/缓存目录/日志文件。
    const QCommandLineOption instanceOption(
        QStringList{QStringLiteral("i"), QStringLiteral("instance")},
        QStringLiteral("实例序号（从 1 开始，同一设备多开时必填不同值）"),
        QStringLiteral("n"),
        qEnvironmentVariable("SP_INSTANCE", QStringLiteral("1")));
    // 视频解码后端：auto=优先硬解、失败回退软解（默认）；hw=强制硬解；sw=强制软解。
    // 用于分播 A/B：判定 D3D11VA 偶发不供帧是否造成同步漂移。
    const QCommandLineOption videoDecodeOption(
        QStringList{QStringLiteral("video-decode")},
        QStringLiteral("视频解码后端：auto/hw/sw（默认 auto）"), QStringLiteral("mode"),
        qEnvironmentVariable("SP_VIDEO_DECODE", QStringLiteral("auto")));
    // 主播端启动即开启自动播放（测试环境/无人值守使用，等价于勾选系统菜单）。
    const QCommandLineOption autoPlayOption(
        QStringLiteral("auto-play"),
        QStringLiteral("启动后按播放列表顺序自动播放（仅主播）"),
        QString(),
        qEnvironmentVariable("SP_AUTO_PLAY"));
    // 测试环境：主播端启动后自动选中播放列表首项并预热。
    const QCommandLineOption autoSelectPlaylistOption(
        QStringLiteral("auto-select-playlist"),
        QStringLiteral("启动后自动选中播放列表首项（仅主播）"),
        QString(),
        qEnvironmentVariable("SP_AUTO_SELECT_PLAYLIST"));
    // 灯光（仅 Follow 生效）：不配置目录时完全不加载插件。
    const QCommandLineOption lightingEnabledOption(
        QStringLiteral("lighting"),
        QStringLiteral("启用 Follow 灯光输出"),
        QString(),
        qEnvironmentVariable("SP_LIGHTING"));
    const QCommandLineOption lightingDirOption(
        QStringLiteral("lighting-dir"),
        QStringLiteral("灯光素材源目录（.artrec）"), QStringLiteral("dir"),
        qEnvironmentVariable("SP_LIGHTING_DIR"));
    const QCommandLineOption lightingCacheDirOption(
        QStringLiteral("lighting-cache-dir"),
        QStringLiteral("灯光缓存目录（默认 <cache>/lighting）"), QStringLiteral("dir"));
    // 来源维度：播放端只支持文件；UDP 输入仅服务端录制使用。
    const QCommandLineOption lightingSourceOption(
        QStringLiteral("lighting-source"),
        QStringLiteral("灯光来源（播放端仅支持 file）"), QStringLiteral("kind"),
        qEnvironmentVariable("SP_LIGHTING_SOURCE"));
    const QCommandLineOption artnetTargetOption(
        QStringLiteral("artnet-target"),
        QStringLiteral("Art-Net 目标地址"), QStringLiteral("host"),
        qEnvironmentVariable("SP_ARTNET_TARGET"));
    const QCommandLineOption dmxPortOption(
        QStringLiteral("dmx-port"), QStringLiteral("DMX512 串口名"), QStringLiteral("port"));
    const QCommandLineOption dmxBaudOption(
        QStringLiteral("dmx-baud"), QStringLiteral("DMX512 波特率"), QStringLiteral("baud"));
    const QCommandLineOption dmxUniverseOption(
        QStringLiteral("dmx-universe"), QStringLiteral("DMX512 Universe"), QStringLiteral("n"));
    // 周期类策略：默认值等同于基线，现场可调。
    const QCommandLineOption snapshotIntervalOption(
        QStringLiteral("snapshot-interval-ms"),
        QStringLiteral("主播快照上报周期（毫秒，默认 1000）"), QStringLiteral("ms"),
        qEnvironmentVariable("SP_SNAPSHOT_INTERVAL_MS"));
    const QCommandLineOption timecodeIntervalOption(
        QStringLiteral("timecode-interval-ms"),
        QStringLiteral("时间码发送周期（毫秒，默认 50）"), QStringLiteral("ms"));
    const QCommandLineOption timecodeOutputsOption(
        QStringLiteral("timecode-outputs"),
        QStringLiteral("时间码输出（逗号分隔：udp,midi,slot，默认 udp）"),
        QStringLiteral("list"));
    const QCommandLineOption timecodeMidiDeviceOption(
        QStringLiteral("timecode-midi-device"),
        QStringLiteral("MIDI 输出设备索引（-1=系统默认）"), QStringLiteral("index"));
    // 调试分档锁：仅显式传入时才启用；默认 0=全部放开，不打印门禁日志。
    const QCommandLineOption gateLevelOption(
        QStringLiteral("gate-level"),
        QStringLiteral("调试分档锁（0=全部放开，默认不启用）"),
        QStringLiteral("level"), QStringLiteral("0"));
#if defined(SP_ENABLE_SHAREPANEL_AV)
    // SharePanel 音视频管理服务器接入：上联接入服务器 19600，由服务器分配
    // 到房间成员面 19604；此时不再连接旧 SyncPlayer 房间服务器。
    const QCommandLineOption sharepanelAvOption(
        QStringLiteral("sharepanel-av"),
        QStringLiteral("启用 SharePanel 音视频管理服务器模式（可用 [sharepanel]/enabled 配置）"));
    const QCommandLineOption spCenterHostOption(
        QStringLiteral("sharepanel-center-host"),
        QStringLiteral("SharePanel 接入服务器地址"), QStringLiteral("host"),
        qEnvironmentVariable("SP_AV_CENTER_HOST", QStringLiteral("192.168.1.13")));
    const QCommandLineOption spCenterPortOption(
        QStringLiteral("sharepanel-center-port"),
        QStringLiteral("SharePanel 接入服务器端口"), QStringLiteral("port"),
        qEnvironmentVariable("SP_AV_CENTER_PORT", QStringLiteral("19600")));
    const QCommandLineOption spAccountOption(
        QStringLiteral("sharepanel-account"),
        QStringLiteral("SharePanel 播放器账号"), QStringLiteral("account"),
        qEnvironmentVariable("SP_AV_ACCOUNT"));
    const QCommandLineOption spPasswordOption(
        QStringLiteral("sharepanel-password"),
        QStringLiteral("SharePanel 播放器密码"), QStringLiteral("password"),
        qEnvironmentVariable("SP_AV_PASSWORD"));
    const QCommandLineOption spGuidOption(
        QStringLiteral("sharepanel-guid"),
        QStringLiteral("SharePanel 播放器 GUID"), QStringLiteral("guid"),
        qEnvironmentVariable("SP_AV_GUID"));
    const QCommandLineOption spNameOption(
        QStringLiteral("sharepanel-name"),
        QStringLiteral("SharePanel 播放器名称"), QStringLiteral("name"),
        qEnvironmentVariable("SP_AV_NAME"));
    const QCommandLineOption spMediaRootOption(
        QStringLiteral("sharepanel-media-root"),
        QStringLiteral("SharePanel 本地素材根目录"), QStringLiteral("dir"),
        qEnvironmentVariable("SP_AV_MEDIA_ROOT"));
    const QCommandLineOption spPreviewFpsOption(
        QStringLiteral("sharepanel-preview-fps"),
        QStringLiteral("向电视墙上报视频帧的频率"), QStringLiteral("fps"),
        QStringLiteral("3"));
#endif

    parser.addOption(serverHostOption);
    parser.addOption(serverPortOption);
    parser.addOption(serverBackupPortOption);
    parser.addOption(filePortOption);
    parser.addOption(noDiscoverOption);
    parser.addOption(roomOption);
    parser.addOption(roleOption);
    parser.addOption(macOption);
    parser.addOption(nameOption);
    parser.addOption(materialDirOption);
    parser.addOption(cacheDirOption);
    parser.addOption(tokenOption);
    parser.addOption(epochOption);
    parser.addOption(controlRevOption);
    parser.addOption(configOption);
    parser.addOption(instanceOption);
    parser.addOption(videoDecodeOption);
    parser.addOption(autoPlayOption);
    parser.addOption(autoSelectPlaylistOption);
    parser.addOption(lightingEnabledOption);
    parser.addOption(lightingDirOption);
    parser.addOption(lightingCacheDirOption);
    parser.addOption(lightingSourceOption);
    parser.addOption(artnetTargetOption);
    parser.addOption(dmxPortOption);
    parser.addOption(dmxBaudOption);
    parser.addOption(dmxUniverseOption);
    parser.addOption(snapshotIntervalOption);
    parser.addOption(timecodeIntervalOption);
    parser.addOption(timecodeOutputsOption);
    parser.addOption(timecodeMidiDeviceOption);
    parser.addOption(gateLevelOption);
#if defined(SP_ENABLE_SHAREPANEL_AV)
    parser.addOption(sharepanelAvOption);
    parser.addOption(spCenterHostOption);
    parser.addOption(spCenterPortOption);
    parser.addOption(spAccountOption);
    parser.addOption(spPasswordOption);
    parser.addOption(spGuidOption);
    parser.addOption(spNameOption);
    parser.addOption(spMediaRootOption);
    parser.addOption(spPreviewFpsOption);
#endif
    parser.process(application);
    startupTrace("args-parsed");

    // 解码策略必须在使用播放器之前生效（进程级）。
    {
        const QString mode = parser.value(videoDecodeOption).trimmed().toLower();
        syncplayer::player::VideoDecodePolicy policy =
            syncplayer::player::VideoDecodePolicy::Auto;
        if (mode == QStringLiteral("hw") || mode == QStringLiteral("hardware")) {
            policy = syncplayer::player::VideoDecodePolicy::Hardware;
        } else if (mode == QStringLiteral("sw") || mode == QStringLiteral("software")) {
            policy = syncplayer::player::VideoDecodePolicy::Software;
        } else if (!mode.isEmpty() && mode != QStringLiteral("auto")) {
            qWarning() << "未知 video-decode 取值：" << mode << "，按 auto 处理";
        }
        syncplayer::player::setVideoDecodePolicy(policy);
        qInfo() << "video-decode policy" << syncplayer::player::videoDecodePolicyName(policy);
    }

    // 读取顺序：命令行 > ini > 环境变量 > 内置默认值。
    QString configPath = parser.value(configOption).trimmed();
    if (configPath.isEmpty()) {
        const QDir appDir(QCoreApplication::applicationDirPath());
        // 优先加载与可执行文件同名的 ini（如 sp_host_ui.ini），便于角色程序开箱即用。
        const QString roleConfig = appDir.filePath(
            QFileInfo(QCoreApplication::applicationFilePath()).completeBaseName() +
            QStringLiteral(".ini"));
        configPath = QFileInfo::exists(roleConfig)
            ? roleConfig
            : appDir.filePath(QStringLiteral("player.ini"));
    }
    const bool hasConfig = QFileInfo::exists(configPath);
    // 让界面/runtime 读写同一份配置文件（ui/startFullscreen、player/roomId 等）。
    QCoreApplication::instance()->setProperty("syncplayer.configPath", configPath);
    QSettings ini(configPath, QSettings::IniFormat);
    // Qt5 的 INI 默认不指定编解码器，非 ASCII 字节会按 Latin-1 解析；
    // 本项目配置文件（含 config 编辑器保存）统一为 UTF-8，必须显式声明，
    // 否则中文 player/name 会变成乱码再发给服务端。
    ini.setIniCodec("UTF-8");
    const auto resolved = [&](const QCommandLineOption& option, const char* key) {
        if (parser.isSet(option)) {
            return parser.value(option);
        }
        const QString fromFile = ini.value(QString::fromLatin1(key)).toString();
        if (!fromFile.isEmpty()) {
            return fromFile;
        }
        return parser.value(option);
    };
    const auto optionalValue = [&](const QCommandLineOption& option, const char* key) {
        return parser.isSet(option) ? parser.value(option)
                                    : ini.value(QString::fromLatin1(key)).toString();
    };
    // 布尔开关：命令行 > ini > 环境变量（选项默认值）> 内置默认。
    const auto resolvedFlag = [&](const QCommandLineOption& option, const char* key,
                                  bool fallback) {
        if (parser.isSet(option)) {
            // 无值开关（如 --auto-play）取到的值为空：出现即视为开启。
            const QString text = parser.value(option).trimmed().toLower();
            if (text.isEmpty()) {
                return true;
            }
            return text == QLatin1String("1") || text == QLatin1String("true")
                || text == QLatin1String("yes") || text == QLatin1String("on");
        }
        QString text = ini.value(QString::fromLatin1(key), parser.value(option)).toString();
        text = text.trimmed().toLower();
        if (text.isEmpty()) {
            return fallback;
        }
        return text == QLatin1String("1") || text == QLatin1String("true")
            || text == QLatin1String("yes") || text == QLatin1String("on");
    };
    const bool autoPlay = resolvedFlag(autoPlayOption, "player/autoPlay", false);
    // 断线自动重连：无命令行开关，直接读配置文件（默认开启）。
    const auto resolvedToggle = [&](const char* key, bool fallback) {
        const QString text =
            ini.value(QString::fromLatin1(key), fallback).toString().trimmed().toLower();
        if (text.isEmpty()) {
            return fallback;
        }
        return !(text == QLatin1String("0") || text == QLatin1String("false")
                 || text == QLatin1String("no") || text == QLatin1String("off"));
    };
    const bool autoReconnect = resolvedToggle("player/autoReconnect", true);
    // 自动选首项：默认关闭；开启后主播端连上服务端会自动选播放列表首项并预热。
    const bool autoSelectPlaylist =
        resolvedFlag(autoSelectPlaylistOption, "player/autoSelectPlaylist", false);
    // 播放中手动切素材：自动播放恒禁止；本项仅在非自动播放时生效。
    const bool manualSwitchEnabled = resolvedToggle("player/manualSwitchEnabled", true);
    // 分播控制开关预留：默认关闭，开启语义（取得主播身份）尚未实现。
    const bool replicaControlEnabled = resolvedToggle("player/replicaControlEnabled", false);
    // Sync-Lock 主播端定位/变速开关：默认关闭，仅 Sync-Lock 主播端生效。
    const bool seekEnabled = resolvedToggle("player/seekEnabled", false);
    const bool rateEnabled = resolvedToggle("player/rateEnabled", false);
    // 服务发现：默认开启；命令行显式指定服务器地址/端口时以命令行为准。
    const bool discoverEnabled =
        resolvedToggle("player/discover", true) && !parser.isSet(noDiscoverOption) &&
        !parser.isSet(serverHostOption) && !parser.isSet(serverPortOption);

    // 时间码：信号槽（进程内）是主路径，默认开启；UDP 与 MIDI 为备用接口，默认关闭。
    const bool timecodeEnabled = resolvedToggle("timecode/enabled", true);
    const QString timecodeIp =
        ini.value(QStringLiteral("timecode/ip"), QStringLiteral("127.0.0.1")).toString().trimmed();
    std::uint16_t timecodePort = 0;
    {
        bool portOk = false;
        const QString portText =
            ini.value(QStringLiteral("timecode/port"), QStringLiteral("19300")).toString().trimmed();
        if (!portText.isEmpty()) {
            timecodePort = portText.toUShort(&portOk);
            if (!portOk) {
                qCritical().noquote() << "无效时间码 UDP 端口:" << portText;
                return 1;
            }
        }
    }
    // 时间码输出可多选：slot（默认主路径）；udp 走旧 JSON；midi 走 MTC（WinMM/ALSA）。
    std::vector<std::string> timecodeOutputs;
    {
        const QString text =
            optionalValue(timecodeOutputsOption, "timecode/outputs").trimmed();
        const QStringList names = text.isEmpty()
            ? QStringList{QStringLiteral("slot")}
            : text.split(QLatin1Char(','), Qt::SkipEmptyParts);
        for (const QString& raw : names) {
            const QString name = raw.trimmed().toLower();
            if (name.isEmpty()) {
                continue;
            }
            if (name != QStringLiteral("udp") && name != QStringLiteral("midi") &&
                name != QStringLiteral("slot")) {
                qWarning().noquote() << "未知时间码输出已忽略:" << name;
                continue;
            }
            timecodeOutputs.push_back(name.toStdString());
        }
    }
    // 只有显式配置 UDP 时才校验地址与端口；备用接口配置非法不得拖累信号槽主路径。
    const bool timecodeUdp =
        std::find(timecodeOutputs.begin(), timecodeOutputs.end(), "udp") !=
        timecodeOutputs.end();
    if (timecodeEnabled && timecodeUdp) {
        QHostAddress timecodeAddress;
        if (timecodePort == 0 || !timecodeAddress.setAddress(timecodeIp)) {
            qCritical().noquote() << "时间码 UDP 外发已开启，但地址或端口无效:"
                                  << timecodeIp << timecodePort;
            return 1;
        }
    }
    int timecodeMidiDevice = -1;
    {
        std::uint64_t parsedDevice = 0;
        if (parseInt(optionalValue(timecodeMidiDeviceOption, "timecode/midiDevice"),
                     parsedDevice) &&
            parsedDevice <= 127) {
            timecodeMidiDevice = static_cast<int>(parsedDevice);
        }
    }

    bool ok = false;
    const std::uint64_t roomId =
        resolved(roomOption, "player/roomId").toULongLong(&ok);
    if (!ok) {
        qCritical().noquote() << "无效房间号";
        return 1;
    }
    const std::uint16_t serverPort =
        resolved(serverPortOption, "player/serverPort").toUShort(&ok);
    if (!ok || serverPort == 0) {
        qCritical().noquote() << "无效服务器端口";
        return 1;
    }
    const std::uint16_t filePort =
        resolved(filePortOption, "player/filePort").toUShort(&ok);
    if (!ok || filePort == 0) {
        qCritical().noquote() << "无效文件通道端口";
        return 1;
    }

    int instance = resolved(instanceOption, "player/instance").toInt(&ok);
    if (!ok || instance < 1) {
        qCritical().noquote() << "无效实例序号（必须 >= 1）";
        return 1;
    }

    const QString roleText = resolved(roleOption, "player/role").trimmed().toLower();
    protocol::Role role = protocol::Role::Replica;
    if (roleText == QStringLiteral("host")) {
        role = protocol::Role::Host;
    } else if (roleText != QStringLiteral("replica")) {
        qCritical().noquote() << "角色必须是 host 或 replica";
        return 1;
    }
    const QString materialDir =
        QFileInfo(resolved(materialDirOption, "player/materialDir")).absoluteFilePath();
    if (!QFileInfo(materialDir).isDir()) {
        qCritical().noquote() << "素材目录不存在:" << materialDir;
        return 1;
    }
    QString cachePath = resolved(cacheDirOption, "player/cacheDir");
    const bool customCacheDirectory = parser.isSet(cacheDirOption) ||
        !qEnvironmentVariable("SP_CACHE_DIR").isEmpty() ||
        !ini.value(QStringLiteral("player/cacheDir")).toString().isEmpty();
    if (!customCacheDirectory) {
        cachePath += role == protocol::Role::Host
            ? QStringLiteral("/host")
            : QStringLiteral("/replica");
    }
    // 多实例必须隔离缓存与清单文件，否则并发读写同一 manifest 会互相干扰。
    if (instance > 1) {
        cachePath += QStringLiteral("/instance-%1").arg(instance);
    }
    const QString cacheDir = QFileInfo(cachePath).absoluteFilePath();
    if (!QDir().mkpath(cacheDir)) {
        qCritical().noquote() << "无法创建缓存目录:" << cacheDir;
        return 1;
    }

    QString macText = resolved(macOption, "player/mac");
    QString nameText = resolved(nameOption, "player/name");
    // 写入配置文件的原始值不带实例后缀，避免重启后后缀重复叠加。
    const QString configMac = macText;
    const QString configName = nameText;
    if (instance > 1) {
        // mac/名称都有协议长度上限：先按后缀长度截断再加后缀，避免编码失败。
        const QString macSuffix = QStringLiteral("-%1").arg(instance);
        const int macKeep =
            static_cast<int>(protocol::kMaxMacBytes) - macSuffix.size();
        macText = macText.left(macKeep > 0 ? macKeep : 0) + macSuffix;

        const QString nameSuffix = QStringLiteral("#%1").arg(instance);
        const int nameKeep =
            static_cast<int>(protocol::kMaxNameBytes) - nameSuffix.size();
        nameText = nameText.left(nameKeep > 0 ? nameKeep : 0) + nameSuffix;
    }

    PlayerRuntimeConfig config;
    config.client.roomId = roomId;
    config.client.role = role;
    config.client.mac = macText.toStdString();
    config.client.name = nameText.toStdString();
    const QString serverHostText = resolved(serverHostOption, "player/serverHost");
    config.serverHost = serverHostText.toStdString();
    // 备用控制端口：默认跟随主端口 +1，显式配置优先。
    std::uint16_t serverBackupPort = 0;
    const QString backupText = resolved(serverBackupPortOption, "player/serverPort2");
    if (!backupText.trimmed().isEmpty()) {
        serverBackupPort = backupText.toUShort(&ok);
        if (!ok || serverBackupPort == serverPort) {
            qCritical().noquote() << "无效备用服务器端口";
            return 1;
        }
    } else if (serverPort < 65535) {
        serverBackupPort = static_cast<std::uint16_t>(serverPort + 1);
    }
    config.serverPort = serverPort;
    config.serverBackupPort = serverBackupPort;
    config.filePort = filePort;
    // UDP 广播发现：查到服务端后覆盖 ini/默认地址，省去逐台修改 IP 与端口。
    if (discoverEnabled) {
        sdk::DiscoveredServer discovered;
        if (sdk::discoverServer(
                protocol::kDiscoveryPort, 700,
                QString::fromLatin1(role == protocol::Role::Host ? "host"
                                                                 : "replica"),
                macText, &discovered)) {
            config.serverHost = discovered.host.toStdString();
            config.serverPort = discovered.controlPort;
            config.serverBackupPort = discovered.backupPort;
            if (discovered.filePort != 0) {
                config.filePort = discovered.filePort;
            }
            // 单 FileServer 同时承载素材与灯光，按发现应答应用灯光文件端口。
            // 依据：docs/architecture/server-discovery.md §6.6。
            if (discovered.lightingFilePort != 0) {
                config.filePort = discovered.lightingFilePort;
            }
            if (discovered.httpPort != 0) {
                config.serverHttpPort = discovered.httpPort;
            }
            qInfo().noquote() << "UDP 服务发现成功：" << discovered.host
                              << "控制端口" << discovered.controlPort
                              << "备用端口" << discovered.backupPort
                              << "文件端口" << config.filePort
                              << "HTTP 端口" << discovered.httpPort
                              << (discovered.name.isEmpty()
                                      ? QString()
                                      : QStringLiteral("节点 %1").arg(discovered.name));
        } else {
            qInfo().noquote() << "UDP 服务发现无应答，使用配置地址"
                              << QString::fromStdString(config.serverHost) << ":"
                              << config.serverPort;
        }
    }
    config.timecode.enabled = timecodeEnabled;
    config.timecode.ip = timecodeIp.toStdString();
    config.timecode.port = timecodePort;
    config.timecode.outputs = timecodeOutputs;
    config.timecode.midiDevice = timecodeMidiDevice;
    config.material.sourceDirectory = materialDir.toStdString();
    config.material.cacheDirectory = cacheDir.toStdString();

    // Phase 4：灯光只在 Follow 生效；未配置目录时完全不加载插件。
    const QString lightingDir = resolved(lightingDirOption, "lighting/sourceDir").trimmed();
    const bool lightingRequested = resolvedFlag(lightingEnabledOption, "lighting/enabled", false);
    QString lightingCacheDir =
        optionalValue(lightingCacheDirOption, "lighting/cacheDir").trimmed();
    if (lightingCacheDir.isEmpty()) {
        lightingCacheDir = QDir(cacheDir).filePath(QStringLiteral("lighting"));
    }
    config.enableLighting = lightingRequested && !lightingDir.isEmpty();
    config.manualSwitchEnabled = manualSwitchEnabled;
    config.replicaControlEnabled = replicaControlEnabled;
    config.seekEnabled = seekEnabled;
    config.rateEnabled = rateEnabled;
    const QString lightingSource =
        optionalValue(lightingSourceOption, "lighting/source").trimmed().toLower();
    if (!lightingSource.isEmpty() && lightingSource != QStringLiteral("file")) {
        qCritical().noquote()
            << "灯光来源不合法：" << lightingSource
            << "（播放端只支持 file；UDP 输入仅服务端录制使用）";
        return 1;
    }
    if (config.enableLighting) {
        if (!QDir().mkpath(lightingCacheDir)) {
            qWarning().noquote() << "无法创建灯光缓存目录" << lightingCacheDir;
        }
        config.lighting.sourceDirectory = lightingDir.toStdString();
        config.lighting.cacheDirectory = lightingCacheDir.toStdString();
        const QString artnetTarget =
            optionalValue(artnetTargetOption, "lighting/artnetTarget").trimmed();
        if (!artnetTarget.isEmpty()) {
            config.lightingOutput.targets.push_back(
                {artnetTarget.toStdString(), 6454});
        }
        config.lightingOutput.dmxPortName =
            optionalValue(dmxPortOption, "lighting/dmxPort").trimmed().toStdString();
        std::uint64_t dmxBaud = 0;
        if (parseInt(optionalValue(dmxBaudOption, "lighting/dmxBaud"), dmxBaud) &&
            dmxBaud > 0) {
            config.lightingOutput.dmxBaudRate = static_cast<int>(dmxBaud);
        }
        std::uint64_t dmxUniverse = 0;
        if (parseInt(optionalValue(dmxUniverseOption, "lighting/dmxUniverse"), dmxUniverse)) {
            config.lightingOutput.dmxUniverse = static_cast<int>(dmxUniverse);
        }
    }

    // 周期类参数：快照 1s、时间码 50ms，均可通过 CLI/ini/env 调整。
    std::uint64_t snapshotMs = 1000;
    if (parseInt(optionalValue(snapshotIntervalOption, "snapshot/intervalMs"), snapshotMs) &&
        snapshotMs > 0) {
        config.snapshotIntervalUs = static_cast<protocol::MonoUs>(snapshotMs) * 1000;
    }
    std::uint64_t timecodeMs = 50;
    if (parseInt(optionalValue(timecodeIntervalOption, "timecode/intervalMs"), timecodeMs) &&
        timecodeMs > 0) {
        config.controller.timecodeIntervalUs =
            static_cast<protocol::MonoUs>(timecodeMs) * 1000;
    }

    const QString tokenText = optionalValue(tokenOption, "player/token");
    if (!tokenText.trimmed().isEmpty()) {
        if (!parseInt(tokenText.trimmed(), config.client.token)) {
            qCritical().noquote() << "无效 token";
            return 1;
        }
    }
    const QString epochText = optionalValue(epochOption, "player/epoch");
    if (!epochText.trimmed().isEmpty()) {
        if (!parseInt(epochText.trimmed(), config.client.lastEpoch)) {
            qCritical().noquote() << "无效 epoch";
            return 1;
        }
    }
    const QString controlRevText = optionalValue(controlRevOption, "player/lastControlRev");
    if (!controlRevText.trimmed().isEmpty()) {
        std::uint64_t value = 0;
        if (!parseInt(controlRevText.trimmed(), value) ||
            value > std::numeric_limits<protocol::ControlRev>::max()) {
            qCritical().noquote() << "无效 last-control-rev";
            return 1;
        }
        config.client.lastControlRev = static_cast<protocol::ControlRev>(value);
    }

    // 配置文件补全：把全部可配置项写入 ini（已存在的键保留用户设置），
    // 让“配置文件”窗口能直接看到并修改所有参数。
    {
        const QString platformName = QGuiApplication::platformName();
        const bool composited = platformName != QLatin1String("eglfs")
            && platformName != QLatin1String("linuxfb")
            && platformName != QLatin1String("minimal");
        bool added = false;
        const auto addDefault = [&](const char* key, const QVariant& value) {
            const QString name = QString::fromLatin1(key);
            if (ini.contains(name)) {
                return;
            }
            ini.setValue(name, value);
            added = true;
        };
        addDefault("player/role", role == protocol::Role::Host ? QStringLiteral("host")
                                                              : QStringLiteral("replica"));
        addDefault("player/serverHost", serverHostText);
        addDefault("player/serverPort", int(serverPort));
        addDefault("player/serverPort2", int(serverBackupPort));
        addDefault("player/filePort", int(filePort));
        addDefault("player/discover", resolvedToggle("player/discover", true));
        addDefault("player/roomId", qulonglong(roomId));
        addDefault("player/instance", instance);
        addDefault("player/mac", configMac);
        addDefault("player/name", configName);
        addDefault("player/materialDir", materialDir);
        addDefault("player/cacheDir", cacheDir);
        addDefault("player/autoPlay", autoPlay);
        addDefault("player/autoSelectPlaylist", autoSelectPlaylist);
        addDefault("player/autoReconnect", autoReconnect);
        addDefault("player/manualSwitchEnabled", manualSwitchEnabled);
        addDefault("player/replicaControlEnabled", replicaControlEnabled);
        addDefault("player/seekEnabled", seekEnabled);
        addDefault("player/rateEnabled", rateEnabled);
        addDefault("snapshot/intervalMs", int(config.snapshotIntervalUs / 1000));
        addDefault("timecode/intervalMs", int(config.controller.timecodeIntervalUs / 1000));
        addDefault("lighting/enabled", config.enableLighting);
        addDefault("lighting/source", QStringLiteral("file"));
        addDefault("lighting/sourceDir", QString::fromStdString(config.lighting.sourceDirectory));
        addDefault("lighting/cacheDir", QString::fromStdString(config.lighting.cacheDirectory));
        addDefault("lighting/artnetTarget", QString());
        addDefault("lighting/dmxPort", QString::fromStdString(config.lightingOutput.dmxPortName));
        addDefault("lighting/dmxBaud", int(config.lightingOutput.dmxBaudRate));
        addDefault("lighting/dmxUniverse", int(config.lightingOutput.dmxUniverse));
        addDefault("timecode/enabled", timecodeEnabled);
        addDefault("timecode/ip", timecodeIp);
        addDefault("timecode/port", timecodePort != 0 ? int(timecodePort) : 19300);
        addDefault("timecode/outputs", QString::fromStdString([&] {
                       QStringList names;
                       for (const std::string& name : config.timecode.outputs) {
                           names << QString::fromStdString(name);
                       }
                       return names.join(QLatin1Char(',')).toStdString();
                   }()));
        addDefault("timecode/midiDevice", config.timecode.midiDevice);
        addDefault("ui/startFullscreen", false);
        addDefault("ui/topmost", false);
        addDefault("ui/toolbarAutoHide", true);
        addDefault("ui/opaqueWindow", !composited);
        if (added) {
            ini.sync();
        }
    }

    QString logError;
    const QString logDirectory =
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("logs"));
    QString logName = role == protocol::Role::Host ? QStringLiteral("host")
                                                   : QStringLiteral("replica");
    if (instance > 1) {
        logName += QStringLiteral("-%1").arg(instance);
    }
    if (!log::Manager::instance().start(logName, logDirectory, &logError)) {
        qCritical().noquote() << logError;
    }
    log::ThemeManager::apply(application);
    startupTrace("theme-applied");

    // SDK 统一输出 → log::Manager：主播端与分播端都走这一段（同一份 main.cpp）。
    sdk::setLogSink([](sdk::LogLevel level, const std::string& line) {
        const QString text = QString::fromStdString(line);
        switch (level) {
        case sdk::LogLevel::Error:
            SP_LOG_ERROR(QStringLiteral("SDK"), text);
            break;
        case sdk::LogLevel::Warning:
            SP_LOG_WARN(QStringLiteral("SDK"), text);
            break;
        case sdk::LogLevel::Debug:
            SP_LOG_DEBUG(QStringLiteral("SDK"), text);
            break;
        default:
            SP_LOG_INFO(QStringLiteral("SDK"), text);
            break;
        }
    });

    // 调试门控：仅当显式传 --gate-level 时启用；不传则全放开且不输出门禁日志。
    {
        using namespace sdk::gates;
        if (parser.isSet(gateLevelOption)) {
            bool levelOk = false;
            const unsigned gateLevel =
                parser.value(gateLevelOption).trimmed().toUInt(&levelOk);
            setEnabled(true);
            setLevel(levelOk ? gateLevel : 0);
            logStates();
        } else {
            setEnabled(false);
            setLevel(0);
        }
    }

    qInfo().noquote() << "配置文件:" << configPath
                      << (hasConfig ? "(已加载)" : "(不存在，使用参数/环境变量)");
    qInfo().noquote() << "SyncPlayer 启动"
                      << "server=" + QString::fromStdString(config.serverHost) + ":" +
                             QString::number(config.serverPort) +
                             (config.serverBackupPort != 0
                                  ? "/" + QString::number(config.serverBackupPort)
                                  : QString()) +
                             " file=" + QString::number(config.filePort) +
                             " http=" + QString::number(config.serverHttpPort)
                      << "room=" + (roomId == protocol::kAutoRoomId
                                        ? QStringLiteral("auto")
                                        : QString::number(roomId))
                      << "role=" + (role == protocol::Role::Host
                                        ? QStringLiteral("host")
                                        : QStringLiteral("replica"))
                      << "instance=" + QString::number(instance)
                      << "mac=" + macText;

    PlayerRuntime runtime(config);
    runtime.setAutoReconnect(autoReconnect);
    startupTrace("runtime-ctor");
    PlayerWindow window(runtime);
    startupTrace("window-ctor");
    window.setWindowTitle(QStringLiteral("SyncPlayer %1").arg(
        role == protocol::Role::Host ? QStringLiteral("主播") : QStringLiteral("分播")));
    QObject::connect(&runtime, &PlayerRuntime::clientStateChanged,
                     &application, [](int state) {
                         SP_LOG_INFO(QStringLiteral("Client"),
                                     QStringLiteral("客户端状态：%1")
                                         .arg(sdk::clientStateName(
                                             static_cast<sdk::ClientState>(state))));
                     });
    QObject::connect(&application, &QCoreApplication::aboutToQuit,
                     &runtime, [&runtime] { runtime.stop(); });

    window.show();
    window.applyStartupWindowMode();
    startupTrace("window-show");
    window.setFocus();
    if (role == protocol::Role::Host && autoPlay) {
        window.setAutoPlay(true);
    }
    if (role == protocol::Role::Host && autoSelectPlaylist) {
        window.setAutoSelectPlaylist(true);
    }
#if defined(SP_ENABLE_SHAREPANEL_AV)
    std::unique_ptr<sp_sharepanel::SharePanelPlayerBridge> sharepanelBridge;
    const bool sharepanelAvEnabled =
        resolvedFlag(sharepanelAvOption, "sharepanel/enabled", false);
    if (sharepanelAvEnabled) {
        sp_sharepanel::SharePanelPlayerBridgeOptions bridgeOptions;
        bridgeOptions.centerHost =
            resolved(spCenterHostOption, "sharepanel/centerHost").toStdString();
        bridgeOptions.centerPort =
            resolved(spCenterPortOption, "sharepanel/centerPort").toUShort(&ok);
        if (!ok || bridgeOptions.centerPort == 0) {
            qCritical().noquote() << "无效 SharePanel 接入服务器端口";
            return 2;
        }
        bridgeOptions.account =
            resolved(spAccountOption, "sharepanel/account").toStdString();
        bridgeOptions.password =
            resolved(spPasswordOption, "sharepanel/password").toStdString();
        bridgeOptions.guid =
            resolved(spGuidOption, "sharepanel/guid").toStdString();
        bridgeOptions.name =
            resolved(spNameOption, "sharepanel/name").toStdString();
        bridgeOptions.mediaRoot =
            resolved(spMediaRootOption, "sharepanel/mediaRoot").toStdString();
        bridgeOptions.previewFps =
            resolved(spPreviewFpsOption, "sharepanel/previewFps").toInt();
        bridgeOptions.statusReportIntervalMs = 2000;
        if (bridgeOptions.guid.empty()) {
            bridgeOptions.guid = macText.toStdString();
        }
        if (bridgeOptions.name.empty()) {
            bridgeOptions.name = nameText.toStdString();
        }
        if (bridgeOptions.account.empty() || bridgeOptions.password.empty() ||
            bridgeOptions.guid.empty()) {
            qCritical().noquote()
                << "SharePanel AV 模式需要 account、password 与 guid（[sharepanel] 或命令行）";
            return 2;
        }

        sharepanelBridge =
            std::make_unique<sp_sharepanel::SharePanelPlayerBridge>(bridgeOptions);
        sharepanelBridge->setPositionProvider([&runtime]() -> std::int64_t {
            return static_cast<std::int64_t>(runtime.positionUs());
        });
        sharepanelBridge->setPlaybackHandler(
            [&](const spgs::player::PlayerPlaybackState& state,
                const spgs::control::PlayerCommandEvent& event) {
                if (event.action == "pause") {
                    runtime.pauseLocalPlayback();
                    return;
                }
                if (event.action == "play" && !state.playing) {
                    runtime.resumeLocalPlayback();
                    return;
                }
                const QString materialId =
                    state.params.value(QStringLiteral("materialId")).toString().trimmed();
                const QString category =
                    state.params.value(QStringLiteral("category")).toString().trimmed();
                if (materialId.isEmpty()) {
                    return;
                }
                const QString localPath =
                    sharepanelBridge->resolveLocalMaterial(materialId, category);
                if (localPath.isEmpty()) {
                    SP_LOG_WARN(QStringLiteral("SharePanelAV"),
                                QStringLiteral("本地素材尚未就绪：%1 / %2")
                                    .arg(category, materialId));
                    return;
                }
                const std::int64_t startUs = state.localStartAtMonoUs > 0
                    ? state.localStartAtMonoUs : state.startAtHostMonoUs;
                const std::int64_t nowUs = static_cast<std::int64_t>(
                    syncplayer::transport::steadyNowMonoUs());
                const std::int64_t positionUs = startUs > 0
                    ? std::max<std::int64_t>(0, nowUs - startUs) : 0;
                QString playError;
                if (!runtime.playLocalFile(
                        localPath, playError,
                        static_cast<protocol::PositionUs>(positionUs))) {
                    SP_LOG_ERROR(QStringLiteral("SharePanelAV"),
                                 QStringLiteral("播放失败：%1 %2")
                                     .arg(localPath, playError));
                }
            });
        const QString avMetaPrefix = QStringLiteral("SharePanel 音视频管理服务器 · %1:%2 · ")
            .arg(QString::fromStdString(bridgeOptions.centerHost))
            .arg(bridgeOptions.centerPort);
        window.setExternalTitleMeta(avMetaPrefix + QStringLiteral("连接中"));
        sharepanelBridge->setStateHandler([&window, avMetaPrefix](bool ready,
                                                                  const std::string& error) {
            qInfo().noquote() << "SharePanel AV 连接状态"
                              << (ready ? QStringLiteral("就绪") : QStringLiteral("断开"))
                              << QString::fromStdString(error);
            window.setExternalTitleMeta(avMetaPrefix +
                (ready ? QStringLiteral("在线") : QStringLiteral("断开重连中")));
        });
        window.setWindowTitle(QStringLiteral("SharePanel %1 · %2")
            .arg(role == protocol::Role::Host ? QStringLiteral("主播")
                                              : QStringLiteral("分播"),
                 QString::fromStdString(bridgeOptions.guid)));
    }
#endif

    startupTrace("before-runtime-start");
#if defined(SP_ENABLE_SHAREPANEL_AV)
    if (sharepanelBridge) {
        qInfo().noquote() << "SharePanel AV 模式启用：guid="
                          << QString::fromStdString(sharepanelBridge->guid());
        sharepanelBridge->start();
        startupTrace("sharepanel-bridge-started");
        return application.exec();
    }
#endif
    if (!runtime.start()) {
        SP_LOG_ERROR(QStringLiteral("Client"), QStringLiteral("无法启动客户端，请检查服务器地址与端口"));
        QMessageBox::critical(&window, QStringLiteral("SyncPlayer"),
                              QStringLiteral("无法启动客户端，请检查服务器地址与端口。"));
        return 1;
    }
    startupTrace("runtime-started");
    return application.exec();
}
