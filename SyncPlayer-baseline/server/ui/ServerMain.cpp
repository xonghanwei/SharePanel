#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QHostAddress>
#include <QLockFile>
#include <QMessageBox>
#include <QSettings>
#include <QStringList>
#include <QTcpSocket>

#include <algorithm>
#include <utility>
#include <vector>

#include "ServerCore.h"

#include "syncplayer/log/Log.h"
#include "syncplayer/log/ThemeManager.h"
#include "syncplayer/protocol/Discovery.h"
#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/protocol/WireTypes.h"

namespace {

// 单例保护：向已运行实例的控制端口发送退出指令。
bool requestRunningServerExit(quint16 port)
{
    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, port);
    if (!socket.waitForConnected(800)) {
        return false;
    }
    syncplayer::protocol::ShutdownRequest request;
    request.magic = syncplayer::protocol::kShutdownMagic;
    std::vector<std::uint8_t> frame;
    if (!syncplayer::protocol::encodeMessage(request, frame).ok()) {
        return false;
    }
    socket.write(reinterpret_cast<const char*>(frame.data()),
                 static_cast<qint64>(frame.size()));
    (void)socket.waitForBytesWritten(800);
    socket.disconnectFromHost();
    return true;
}

std::vector<syncplayer::protocol::RoomId> parseRoomIds(const QString& text)
{
    QString normalized = text;
    normalized.replace(QLatin1Char(';'), QLatin1Char(','));
    normalized.replace(QLatin1Char(' '), QLatin1Char(','));
    normalized.replace(QLatin1Char('\t'), QLatin1Char(','));

    std::vector<syncplayer::protocol::RoomId> rooms;
    const QStringList parts = normalized.split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (const QString& part : parts) {
        bool ok = false;
        const qulonglong value = part.trimmed().toULongLong(&ok);
        if (!ok || value == 0) {
            continue;
        }
        const auto roomId = static_cast<syncplayer::protocol::RoomId>(value);
        // 房间总数上限 4（编号 1–4）：配置中的更高编号忽略。
        if (roomId > 4) {
            continue;
        }
        if (std::find(rooms.begin(), rooms.end(), roomId) == rooms.end()) {
            rooms.push_back(roomId);
        }
    }
    if (rooms.empty()) {
        // 未配置房间时默认提供房间 1~4：每个房间独立保存属性（如播放模式），
        // 空房间可单独设置，避免只有房间 1 时属性无处设置。
        for (syncplayer::protocol::RoomId roomId = 1; roomId <= 4; ++roomId) {
            rooms.push_back(roomId);
        }
    }
    return rooms;
}

} // namespace

int main(int argc, char** argv)
{
    QApplication application(argc, argv);
    QApplication::setApplicationName(QStringLiteral("SyncPlayerServer"));
    QApplication::setOrganizationName(QStringLiteral("SyncPlayer"));

    QString logError;
    const QString logDirectory =
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("logs"));
    if (!syncplayer::log::Manager::instance().start(QStringLiteral("server"), logDirectory,
                                                    &logError)) {
        qCritical().noquote() << logError;
    }
    syncplayer::log::ThemeManager::apply(application);

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("SyncPlayer 服务端管理界面"));
    parser.addHelpOption();

    const QCommandLineOption portOption(
        QStringList{QStringLiteral("p"), QStringLiteral("port")},
        QStringLiteral("监听端口"), QStringLiteral("port"), QStringLiteral("19100"));
    const QCommandLineOption filePortOption(
        QStringLiteral("file-port"),
        QStringLiteral("素材文件通道端口"), QStringLiteral("port"),
        QStringLiteral("9900"));
    const QCommandLineOption roomOption(
        QStringList{QStringLiteral("r"), QStringLiteral("room")},
        QStringLiteral("兼容单房间号"), QStringLiteral("room"));
    const QCommandLineOption roomsOption(
        QStringLiteral("rooms"),
        QStringLiteral("房间号列表，逗号分隔（如 1,2,3）"), QStringLiteral("ids"));
    const QCommandLineOption bindOption(
        QStringLiteral("bind-address"),
        QStringLiteral("监听网卡地址；留空=监听所有网卡"), QStringLiteral("addr"));
    const QCommandLineOption materialOption(
        QStringList{QStringLiteral("m"), QStringLiteral("material")},
        QStringLiteral("默认播放素材"), QStringLiteral("file"));
    const QCommandLineOption materialDirOption(
        QStringLiteral("material-dir"),
        QStringLiteral("素材存放目录（默认 <程序目录>/materials）"), QStringLiteral("dir"));
    // 测试环境：启动时扫描素材目录并写入素材库，避免播放列表为空。
    const QCommandLineOption rescanMaterialsOption(
        QStringLiteral("rescan-materials"),
        QStringLiteral("启动后立即扫描素材目录并更新素材库"));
    const QCommandLineOption configOption(
        QStringList{QStringLiteral("f"), QStringLiteral("config")},
        QStringLiteral("配置文件路径（默认 <程序目录>/server.ini）"),
        QStringLiteral("file"));
    const QCommandLineOption adminPortOption(
        QStringLiteral("admin-port"),
        QStringLiteral("HTTP 管理/Web 预留端口；0=禁用"), QStringLiteral("port"),
        QStringLiteral("8080"));
    const QCommandLineOption adminBindOption(
        QStringLiteral("admin-bind"),
        QStringLiteral("HTTP 管理接口绑定地址（默认仅回环）"), QStringLiteral("addr"));
    const QCommandLineOption adminTokenOption(
        QStringLiteral("admin-token"),
        QStringLiteral("管理写接口 Bearer Token"), QStringLiteral("token"));
    const QCommandLineOption uiHttpPortOption(
        QStringLiteral("ui-http-port"),
        QStringLiteral("Web UI HTTP 承载端口；0=禁用"), QStringLiteral("port"),
        QStringLiteral("0"));
    const QCommandLineOption uiHttpBindOption(
        QStringLiteral("ui-http-bind"),
        QStringLiteral("Web UI HTTP 绑定地址（默认仅回环）"), QStringLiteral("addr"),
        QStringLiteral("127.0.0.1"));
    const QCommandLineOption nodeIdOption(
        QStringLiteral("node-id"), QStringLiteral("节点标识"), QStringLiteral("id"),
        QStringLiteral("node-1"));
    const QCommandLineOption maxRoomsOption(
        QStringLiteral("max-rooms"), QStringLiteral("最大房间数（默认 4，编号 1–4）"),
        QStringLiteral("count"), QStringLiteral("4"));
    const QCommandLineOption maxHostsOption(
        QStringLiteral("max-hosts-per-room"),
        QStringLiteral("每房间主播上限（当前协议固定 1）"), QStringLiteral("count"),
        QStringLiteral("1"));
    const QCommandLineOption maxReplicasOption(
        QStringLiteral("max-replicas-per-room"),
        QStringLiteral("每房间分播上限（默认 5，含主播共 6 人；协议最大 8）"),
        QStringLiteral("count"), QStringLiteral("5"));
    const QCommandLineOption maxMembersOption(
        QStringLiteral("max-members-per-room"),
        QStringLiteral("每房间总人数上限（含主播）；默认取 maxReplicasPerRoom + 1"),
        QStringLiteral("count"));
    const QCommandLineOption followJoinWindowOption(
        QStringLiteral("follow-join-window-sec"),
        QStringLiteral("Follow 首窗时长（秒，默认 30；0=不限制）"),
        QStringLiteral("sec"), QStringLiteral("30"));
    const QCommandLineOption followLoadAckOption(
        QStringLiteral("follow-load-ack-timeout-sec"),
        QStringLiteral("Follow 加载回执重问间隔（秒，默认 3；0=不限制）"),
        QStringLiteral("sec"), QStringLiteral("3"));
    const QCommandLineOption followPlayingAckOption(
        QStringLiteral("follow-playing-ack-timeout-sec"),
        QStringLiteral("Follow 开播后播放回执超时（秒，默认 3；0=不限制）"),
        QStringLiteral("sec"), QStringLiteral("3"));
    const QCommandLineOption followInterRoundOption(
        QStringLiteral("follow-inter-round-window-sec"),
        QStringLiteral("Follow 轮间进房窗口（秒，默认 1；0=不限制）"),
        QStringLiteral("sec"), QStringLiteral("1"));
    const QCommandLineOption discoveryIntervalOption(
        QStringLiteral("discovery-interval-ms"),
        QStringLiteral("服务端房间状态 UDP 广播间隔（毫秒，0=关闭）"),
        QStringLiteral("ms"), QStringLiteral("2000"));
    const QCommandLineOption uiOption(
        QStringLiteral("ui"),
        QStringLiteral("UI 实现：headless|widgets|qml|web（默认 widgets）"),
        QStringLiteral("kind"), QStringLiteral("widgets"));
    parser.addOptions({portOption, filePortOption, roomOption, roomsOption, bindOption,
                       materialOption, materialDirOption, rescanMaterialsOption, configOption,
                       adminPortOption,
                       adminBindOption, adminTokenOption, nodeIdOption, maxRoomsOption,
                       maxHostsOption, maxReplicasOption, maxMembersOption,
                       followJoinWindowOption, followLoadAckOption, followPlayingAckOption,
                       followInterRoundOption, discoveryIntervalOption,
                       uiOption, uiHttpPortOption, uiHttpBindOption});
    parser.process(application);

    // 读取顺序：命令行 > ini > 内置默认值。
    QString configPath = parser.value(configOption).trimmed();
    if (configPath.isEmpty()) {
        configPath = QDir(QCoreApplication::applicationDirPath())
                         .filePath(QStringLiteral("server.ini"));
    }
    const bool hasConfig = QFileInfo::exists(configPath);
    QSettings ini(configPath, QSettings::IniFormat);
    const auto resolved = [&](const QCommandLineOption& option, const char* key,
                              const QString& fallback) {
        if (parser.isSet(option)) {
            return parser.value(option);
        }
        const QString fromFile = ini.value(QString::fromLatin1(key)).toString();
        return fromFile.isEmpty() ? fallback : fromFile;
    };
    if (hasConfig) {
        qInfo().noquote() << "配置文件:" << configPath << "(已加载)";
    }
    // 49100 为三端约定的固定发现端口，不允许通过配置修改。
    const QString discoveryPortText =
        ini.value(QStringLiteral("discovery/port")).toString().trimmed();
    if (!discoveryPortText.isEmpty() &&
        discoveryPortText.toUShort() != syncplayer::protocol::kDiscoveryPort) {
        qWarning().noquote()
            << "发现端口固定为" << syncplayer::protocol::kDiscoveryPort
            << "，已忽略 discovery/port=" << discoveryPortText;
    }

    bool portOk = false;
    const quint16 port =
        static_cast<quint16>(resolved(portOption, "server/port",
                                      parser.value(portOption))
                                 .toUShort(&portOk));
    if (!portOk || port == 0) {
        qCritical("invalid --port");
        return 2;
    }

    bool filePortOk = false;
    const quint16 filePort =
        static_cast<quint16>(resolved(filePortOption, "fileserver/port",
                                      parser.value(filePortOption))
                                 .toUShort(&filePortOk));
    if (!filePortOk || filePort == 0) {
        qCritical("invalid --file-port");
        return 2;
    }

    bool adminPortOk = false;
    const quint16 adminPort =
        static_cast<quint16>(resolved(adminPortOption, "admin/port",
                                      parser.value(adminPortOption))
                                 .toUShort(&adminPortOk));
    if (!adminPortOk) {
        qCritical("invalid --admin-port");
        return 2;
    }
    const QString adminBind =
        resolved(adminBindOption, "admin/bindAddress", QStringLiteral("127.0.0.1")).trimmed();
    const QString adminToken = resolved(adminTokenOption, "admin/token", QString());
    const QString fileserverUdpHost =
        ini.value(QStringLiteral("fileserver/udpHost"), QStringLiteral("127.0.0.1"))
            .toString()
            .trimmed();
    const quint16 fileserverUdpPort = static_cast<quint16>(
        ini.value(QStringLiteral("fileserver/udpPort"), 9910).toUInt());
    const QString fileserverToken =
        ini.value(QStringLiteral("fileserver/token")).toString().trimmed();
    bool uiHttpPortOk = false;
    const quint16 uiHttpPort =
        static_cast<quint16>(resolved(uiHttpPortOption, "ui/httpPort",
                                      parser.value(uiHttpPortOption))
                                 .toUShort(&uiHttpPortOk));
    if (!uiHttpPortOk) {
        qCritical("invalid --ui-http-port");
        return 2;
    }
    const QString uiHttpBind =
        resolved(uiHttpBindOption, "ui/httpBindAddress", QStringLiteral("127.0.0.1")).trimmed();
    const QString nodeId =
        resolved(nodeIdOption, "admin/nodeId", parser.value(nodeIdOption)).trimmed();

    bool maxRoomsOk = false;
    int maxRooms =
        resolved(maxRoomsOption, "server/maxRooms", parser.value(maxRoomsOption))
            .toInt(&maxRoomsOk);
    if (!maxRoomsOk || maxRooms <= 0) {
        qCritical("invalid --max-rooms (>=1)");
        return 2;
    }
    if (maxRooms > 4) {
        // 配置硬上限：不允许静默截断，直接拒绝启动并说明原因。
        qCritical().noquote()
            << "房间总数上限为 4（配置值：" << maxRooms << "），拒绝启动";
        return 2;
    }
    bool maxHostsOk = false;
    int maxHostsPerRoom =
        resolved(maxHostsOption, "server/maxHostsPerRoom",
                 parser.value(maxHostsOption))
            .toInt(&maxHostsOk);
    if (!maxHostsOk || maxHostsPerRoom < 1) {
        qCritical("invalid --max-hosts-per-room");
        return 2;
    }
    if (maxHostsPerRoom != 1) {
        qWarning().noquote()
            << "当前协议每房间只支持 1 个主播，已强制为 1（配置值："
            << maxHostsPerRoom << "）";
        maxHostsPerRoom = 1;
    }
    bool maxReplicasOk = false;
    int maxReplicasPerRoom =
        resolved(maxReplicasOption, "server/maxReplicasPerRoom",
                 parser.value(maxReplicasOption))
            .toInt(&maxReplicasOk);
    if (!maxReplicasOk || maxReplicasPerRoom < 1 || maxReplicasPerRoom > 29) {
        qCritical("invalid --max-replicas-per-room (1..29)");
        return 2;
    }
    // Follow 首窗：默认 30s，走配置文件；0 表示不限制。
    const QString joinWindowText =
        resolved(followJoinWindowOption, "server/followJoinWindowSec", QString());
    int followJoinWindowSec = 30;
    if (!joinWindowText.trimmed().isEmpty()) {
        bool joinWindowOk = false;
        followJoinWindowSec = joinWindowText.toInt(&joinWindowOk);
        if (!joinWindowOk || followJoinWindowSec < 0 || followJoinWindowSec > 3600) {
            qCritical("invalid --follow-join-window-sec (需 0..3600)");
            return 2;
        }
    }
    // Follow 加载回执重问间隔：默认 3s，走配置文件；0 表示不限制。
    const QString loadAckText =
        resolved(followLoadAckOption, "server/followLoadAckTimeoutSec", QString());
    int followLoadAckTimeoutSec = 3;
    if (!loadAckText.trimmed().isEmpty()) {
        bool loadAckOk = false;
        followLoadAckTimeoutSec = loadAckText.toInt(&loadAckOk);
        if (!loadAckOk || followLoadAckTimeoutSec < 0 || followLoadAckTimeoutSec > 600) {
            qCritical("invalid --follow-load-ack-timeout-sec (需 0..600)");
            return 2;
        }
    }
    // Follow 开播后播放回执：默认 3s，走配置文件；0 表示不限制。
    const QString playingAckText =
        resolved(followPlayingAckOption, "server/followPlayingAckTimeoutSec", QString());
    int followPlayingAckTimeoutSec = 3;
    if (!playingAckText.trimmed().isEmpty()) {
        bool playingAckOk = false;
        followPlayingAckTimeoutSec = playingAckText.toInt(&playingAckOk);
        if (!playingAckOk || followPlayingAckTimeoutSec < 0 || followPlayingAckTimeoutSec > 600) {
            qCritical("invalid --follow-playing-ack-timeout-sec (需 0..600)");
            return 2;
        }
    }
    // 房层只接收并使用该值，不再自行推算。
    const QString interRoundText =
        resolved(followInterRoundOption, "server/followInterRoundWindowSec", QString());
    int followInterRoundWindowSec = 10;
    if (!interRoundText.trimmed().isEmpty()) {
        bool interRoundOk = false;
        followInterRoundWindowSec = interRoundText.toInt(&interRoundOk);
        if (!interRoundOk || followInterRoundWindowSec < 0 || followInterRoundWindowSec > 600) {
            qCritical("invalid --follow-inter-round-window-sec (需 0..600)");
            return 2;
        }
    }
    // 房层只接收并使用该值，不再自行推算。
    const QString maxMembersText =        resolved(maxMembersOption, "server/maxMembersPerRoom", QString());
    int maxMembersPerRoom = maxReplicasPerRoom + 1;
    if (!maxMembersText.trimmed().isEmpty()) {
        bool maxMembersOk = false;
        maxMembersPerRoom = maxMembersText.toInt(&maxMembersOk);
        if (!maxMembersOk || maxMembersPerRoom < maxReplicasPerRoom + 1 ||
            maxMembersPerRoom > 30) {
            qCritical("invalid --max-members-per-room (需 >= 分播上限+1 且 <= 30)");
            return 2;
        }
    }
    bool intervalOk = false;
    const int discoveryBroadcastIntervalMs =
        resolved(discoveryIntervalOption, "discovery/broadcastIntervalMs",
                 parser.value(discoveryIntervalOption))
            .toInt(&intervalOk);
    if (!intervalOk || discoveryBroadcastIntervalMs < 0 ||
        discoveryBroadcastIntervalMs > 3'600'000) {
        qCritical("invalid --discovery-interval-ms (0..3600000)");
        return 2;
    }

    // 房间列表：--rooms > --room > server/rooms > server/room > 1。
    QString roomsText;
    if (parser.isSet(roomsOption)) {
        roomsText = parser.value(roomsOption);
    } else if (parser.isSet(roomOption)) {
        roomsText = parser.value(roomOption);
    } else {
        roomsText = ini.value(QStringLiteral("server/rooms")).toString();
        if (roomsText.trimmed().isEmpty()) {
            roomsText = ini.value(QStringLiteral("server/room")).toString();
        }
    }
    std::vector<syncplayer::protocol::RoomId> roomIds = parseRoomIds(roomsText);
    // 未显式配置房间号时，按 maxRooms 生成 1..maxRooms（默认 4 个房间）。
    if (roomIds.empty()) {
        for (int index = 1; index <= maxRooms; ++index) {
            roomIds.push_back(static_cast<syncplayer::protocol::RoomId>(index));
        }
    }
    if (roomIds.size() > static_cast<std::size_t>(maxRooms)) {
        qCritical().noquote() << "房间数" << roomIds.size() << "超过上限" << maxRooms
                              << "，拒绝启动";
        return 2;
    }
    // 容量硬上限：所有房间容量合计 ≤ 30（每房人数含主播）。
    if (roomIds.size() * static_cast<std::size_t>(maxMembersPerRoom) > 30) {
        qCritical().noquote()
            << "房间总容量超限：" << roomIds.size() << " 房 × " << maxMembersPerRoom
            << " 人 = " << roomIds.size() * static_cast<std::size_t>(maxMembersPerRoom)
            << "，上限 30，拒绝启动";
        return 2;
    }

    // 监听地址：命令行 > ini；留空表示监听所有网卡。
    const QString bindAddress =
        parser.isSet(bindOption)
            ? parser.value(bindOption).trimmed()
            : ini.value(QStringLiteral("server/bindAddress")).toString().trimmed();

    QString materialDir =
        resolved(materialDirOption, "server/materialDir",
                 QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("materials")))
            .trimmed();
    if (materialDir.isEmpty()) {
        materialDir = QDir(QCoreApplication::applicationDirPath())
                          .filePath(QStringLiteral("materials"));
    } else if (QFileInfo(materialDir).isRelative()) {
        materialDir = QDir(QCoreApplication::applicationDirPath()).filePath(materialDir);
    }
    if (!QDir().mkpath(materialDir)) {
        qCritical().noquote() << "无法创建素材目录:" << materialDir;
        return 1;
    }

    QStringList roomNames;
    for (const auto roomId : roomIds) {
        roomNames.append(QString::number(roomId));
    }

    // 单例：同一素材目录只允许一个服务端进程。旧实例残留时先通过控制端口请它退出。
    QLockFile instanceLock(
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("server.lock")));
    instanceLock.setStaleLockTime(0);
    bool locked = instanceLock.tryLock(0);
    if (!locked) {
        const bool notified = requestRunningServerExit(port);
        qInfo().noquote() << (notified ? "检测到已运行的服务端，已通过控制端口发送退出指令"
                                       : "检测到已运行的服务端，正在等待其释放端口");
        // 给旧实例留出退出时间；期间 QLockFile 也会清理已退出的进程留下的锁。
        locked = instanceLock.tryLock(15000);
    }
    if (!locked) {
        qCritical("another SyncPlayer server is still running; shutdown request timed out");
        QMessageBox::critical(
            nullptr, QStringLiteral("SyncPlayer 服务端"),
            QStringLiteral("已有服务端实例正在运行，且未在 15 秒内退出。\n"
                           "请手动结束旧进程后重试。"));
        return 3;
    }

    // UI 实现按配置只选一种；无法识别时回退为 Widgets，保持原有行为。
    syncplayer::serverui::UiKind uiKind = syncplayer::serverui::UiKind::Widgets;
    const QString uiText = resolved(uiOption, "server/ui", parser.value(uiOption)).trimmed();
    if (!syncplayer::serverui::parseUiKind(uiText, uiKind)) {
        qWarning().noquote() << "无法识别的 UI 实现" << uiText << "，回退为 widgets";
        uiKind = syncplayer::serverui::UiKind::Widgets;
    }

    // HTTP 归属：Web UI 模式只启动 Web 承载，旧管理路由停用；其他模式沿用管理路由。
    const QString httpText =
        uiKind == syncplayer::serverui::UiKind::Web
            ? (uiHttpPort == 0
                   ? QStringLiteral("Web UI 禁用")
                   : QStringLiteral("Web UI %1:%2")
                         .arg(uiHttpBind.isEmpty() ? QStringLiteral("127.0.0.1") : uiHttpBind)
                         .arg(uiHttpPort))
            : (adminPort == 0
                   ? QStringLiteral("管理禁用")
                   : QStringLiteral("管理 %1:%2")
                         .arg(adminBind.isEmpty() ? QStringLiteral("127.0.0.1") : adminBind)
                         .arg(adminPort));

    qInfo().noquote() << "房间:" << roomNames.join(QStringLiteral(","))
                      << "监听地址:" << (bindAddress.isEmpty() ? QStringLiteral("自动(所有网卡)")
                                                               : bindAddress)
                      << "控制端口:" << port
                      << "文件端口:" << filePort
                      << "UI:" << QString::fromLatin1(syncplayer::serverui::uiKindName(uiKind))
                      << "HTTP:" << httpText
                      << "节点:" << (nodeId.isEmpty() ? QStringLiteral("node-1") : nodeId)
                      << "素材目录:" << materialDir;

    // 服务器对象统一创建并持有会话层、房间目录/管家、调度器、异常队列与 UI。
    // main 只负责解析启动参数并把控制权交给服务器对象。
    syncplayer::servercore::ServerConfig serverConfig;
    serverConfig.uiKind = uiKind;
    serverConfig.port = port;
    serverConfig.filePort = filePort;
    serverConfig.roomIds = roomIds;
    serverConfig.bindAddress = bindAddress;
    serverConfig.materialPath =
        resolved(materialOption, "server/material", parser.value(materialOption));
    serverConfig.materialDir = materialDir;
    serverConfig.adminPort = adminPort;
    serverConfig.adminBindAddress =
        adminBind.isEmpty() ? QStringLiteral("127.0.0.1") : adminBind;
    serverConfig.adminToken = adminToken;
    serverConfig.uiHttpPort = uiHttpPort;
    serverConfig.uiHttpBindAddress =
        uiHttpBind.isEmpty() ? QStringLiteral("127.0.0.1") : uiHttpBind;
    serverConfig.nodeId = nodeId.isEmpty() ? QStringLiteral("node-1") : nodeId;
    serverConfig.maxRooms = static_cast<quint16>(maxRooms);
    serverConfig.maxMembersPerRoom = static_cast<quint16>(maxMembersPerRoom);
    serverConfig.followJoinWindowSec = static_cast<quint16>(followJoinWindowSec);
    serverConfig.followLoadAckTimeoutSec = static_cast<quint16>(followLoadAckTimeoutSec);
    serverConfig.followPlayingAckTimeoutSec = static_cast<quint16>(followPlayingAckTimeoutSec);
    serverConfig.followInterRoundWindowSec = static_cast<quint16>(followInterRoundWindowSec);
    serverConfig.maxHostsPerRoom = static_cast<quint16>(maxHostsPerRoom);
    serverConfig.maxReplicasPerRoom = static_cast<quint16>(maxReplicasPerRoom);
    serverConfig.discoveryBroadcastIntervalMs = discoveryBroadcastIntervalMs;
    serverConfig.fileserverUdpHost = fileserverUdpHost;
    serverConfig.fileserverUdpPort = fileserverUdpPort;
    serverConfig.fileserverToken = fileserverToken;

    syncplayer::servercore::ServerCore core(std::move(serverConfig));
    core.start();
    if (parser.isSet(rescanMaterialsOption)) {
        core.rescanMaterials();
    }
    core.startUi();
    return application.exec();
}
