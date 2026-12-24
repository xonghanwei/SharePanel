#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonObject>
#include <QSettings>
#include <QString>

#include <cstdio>
#include <functional>
#include <memory>
#include <string>

#include "syncplayer/fileserver/ControlCodec.h"
#include "syncplayer/fileserver/FileServer.h"
#include "syncplayer/fileserver/QtJsonManifestStore.h"
#include "syncplayer/transport/FileTransferServer.h"

#include "ClientService.h"
#include "ClientSync.h"
#include "ClientWebServer.h"
#include "ControlServer.h"
#include "ManagerConfig.h"
#include "UdpControl.h"

namespace {

QString setting(const QSettings& settings, const char* key, const QString& fallback)
{
    return settings.value(QString::fromLatin1(key), fallback).toString();
}

int runServer(const QSettings& settings, const QString& root, const QString& pipeName,
              quint16 requestedPort, const QString& udpBind, quint16 udpPort,
              const QString& token)
{
    const QDir rootDir(root);
    rootDir.mkpath(QStringLiteral("files"));
    rootDir.mkpath(QStringLiteral("lighting/files"));

    syncplayer::fileserver::QtJsonManifestStore materialStore(
        rootDir.filePath(QStringLiteral("catalog.json")));
    syncplayer::fileserver::QtJsonManifestStore lightingStore(
        rootDir.filePath(QStringLiteral("lighting/catalog.json")));

    syncplayer::fileserver::FileServer files(
        QFile::encodeName(root).toStdString(), materialStore, lightingStore);

    syncplayer::transport::FileTransferServer transfer;
    syncplayer::fileserver::app::ControlServer control(files, transfer);

    files.setCallbacks(
        [&control](syncplayer::protocol::RoomId roomId,
                   syncplayer::protocol::Role role,
                   syncplayer::protocol::Guid sessionId,
                   const syncplayer::protocol::Message& message) {
            return control.sendMessage(roomId, role, sessionId, message);
        },
        [&control](const syncplayer::protocol::Message& message) {
            control.broadcastMessage(message);
        },
        [](const std::string&) { return false; });
    files.setListRefreshGuard([&control](std::string& reason) {
        return control.canRefresh(reason);
    });
    files.setPost([&control](std::function<void()> task) {
        control.post(std::move(task));
    });

    std::string error;
    if (!files.start(error)) {
        std::fprintf(stderr, "[fileserver] start failed: %s\n", error.c_str());
        return 1;
    }

    transfer.setMessageHandler(
        [&control](quint64 connectionId, syncplayer::protocol::RoomId roomId,
                   syncplayer::protocol::Role role,
                   syncplayer::protocol::Guid sessionId,
                   syncplayer::protocol::Message message) {
            control.onFileMessage(connectionId, roomId, role, sessionId,
                                  std::move(message));
        });
    transfer.setClosedHandler(
        [&control](quint64 connectionId, syncplayer::protocol::RoomId roomId,
                   syncplayer::protocol::Role role,
                   syncplayer::protocol::Guid sessionId) {
            control.onFileClosed(connectionId, roomId, role, sessionId);
        });

    bool listening = false;
    for (quint16 offset = 0; offset < 16 && !listening; ++offset) {
        if (transfer.listen(QHostAddress::Any,
                            static_cast<quint16>(requestedPort + offset), error)) {
            listening = true;
        }
    }
    if (!listening) {
        std::fprintf(stderr, "[fileserver] file channel listen failed: %s\n",
                     error.c_str());
        return 1;
    }
    control.setFilePort(transfer.port());

    QString controlError;
    if (!control.listen(pipeName, &controlError)) {
        std::fprintf(stderr, "[fileserver] control pipe failed: %s\n",
                     controlError.toUtf8().constData());
        return 1;
    }

    syncplayer::fileserver::app::UdpControl udp;
    udp.setMode(syncplayer::fileserver::app::UdpControl::Mode::Server);
    udp.setToken(token);
    udp.setRefreshHandler([&files](QString* reason) {
        std::string rescanError;
        if (!files.rescan(rescanError)) {
            if (reason != nullptr) {
                *reason = QString::fromStdString(rescanError);
            }
            return false;
        }
        if (!files.rescanLighting(rescanError)) {
            if (reason != nullptr) {
                *reason = QString::fromStdString(rescanError);
            }
            return false;
        }
        return true;
    });
    udp.setStatusProvider([&files, root] {
        QJsonObject object;
        object.insert(QStringLiteral("mode"), QStringLiteral("server"));
        object.insert(QStringLiteral("root"), root);
        object.insert(QStringLiteral("revision"),
                      static_cast<qint64>(files.revision()));
        object.insert(QStringLiteral("materials"),
                      static_cast<int>(files.materials().size()));
        object.insert(QStringLiteral("lighting"),
                      static_cast<int>(files.lightingMaterials().size()));
        return object;
    });
    QString udpError;
    if (!udp.listen(udpBind, udpPort, &udpError)) {
        std::fprintf(stderr, "[fileserver] udp control listen failed: %s\n",
                     udpError.toUtf8().constData());
    }

    std::fprintf(stdout,
                 "[fileserver] mode=server root=%s port=%u pipe=%s udp=%u materials=%d lighting=%d\n",
                 root.toUtf8().constData(),
                 static_cast<unsigned>(transfer.port()),
                 pipeName.toUtf8().constData(),
                 static_cast<unsigned>(udpPort),
                 static_cast<int>(files.materials().size()),
                 static_cast<int>(files.lightingMaterials().size()));
    std::fflush(stdout);

    return QCoreApplication::exec();
}

int runClient(const QSettings& settings, const QString& root, const QString& udpBind,
              quint16 udpPort, const QString& token)
{
    syncplayer::fileserver::app::ClientSync::Config config;
    config.root = root;
    config.lightingRoot = QDir(root).filePath(QStringLiteral("lighting"));
    config.host = setting(settings, "source/host", QStringLiteral("127.0.0.1"));
    config.filePort = static_cast<quint16>(
        settings.value(QStringLiteral("source/port"), 9900).toUInt());
    config.refreshIntervalSec =
        settings.value(QStringLiteral("source/syncIntervalSec"), 60).toInt();

    syncplayer::fileserver::app::ClientSync sync(config);
    QString error;
    if (!sync.start(&error)) {
        std::fprintf(stderr, "[fileserver] client start failed: %s\n",
                     error.toUtf8().constData());
        return 1;
    }

    syncplayer::fileserver::app::UdpControl udp;
    udp.setMode(syncplayer::fileserver::app::UdpControl::Mode::Client);
    udp.setToken(token);
    udp.setSyncHandler([&sync] { sync.syncNow(); });
    udp.setStatusProvider([&sync] { return sync.status(); });
    const quint16 serverUdpPort = static_cast<quint16>(
        settings.value(QStringLiteral("source/serverUdpPort"), 9910).toUInt());
    udp.setServerTarget(config.host, serverUdpPort);
    QString udpError;
    if (!udp.listen(udpBind, udpPort, &udpError)) {
        std::fprintf(stderr, "[fileserver] udp control listen failed: %s\n",
                     udpError.toUtf8().constData());
    } else if (udpPort != 0) {
        udp.startRegistration(5000);
    }

    std::fprintf(stdout,
                 "[fileserver] mode=client root=%s source=%s:%u lighting=%s udp=%u\n",
                 root.toUtf8().constData(),
                 config.host.toUtf8().constData(),
                 static_cast<unsigned>(config.filePort),
                 config.lightingRoot.toUtf8().constData(),
                 static_cast<unsigned>(udpPort));
    std::fflush(stdout);

    // 设备管理页：复用 sp_manager 的设备端管理栈，由 fileserver 进程直接托管
    // 播放器启动/停止、文件上传下载、配置编辑与升级；素材同步状态也展示在该页内。
    std::unique_ptr<syncplayer::manager::ClientService> deviceService;
    std::unique_ptr<syncplayer::manager::ClientWebServer> deviceWeb;
    if (settings.value(QStringLiteral("device/enabled"), true).toBool()) {
        const QString baseDir = QFileInfo(settings.fileName()).absolutePath();
        QString deviceConfigPath =
            setting(settings, "device/config", QStringLiteral("client.ini"));
        if (QDir::isRelativePath(deviceConfigPath)) {
            deviceConfigPath = QDir(baseDir).filePath(deviceConfigPath);
        }
        if (!QFileInfo::exists(deviceConfigPath)) {
            std::fprintf(stderr,
                         "[fileserver] device web skipped: config not found %s\n",
                         deviceConfigPath.toUtf8().constData());
        } else {
            QString deviceError;
            syncplayer::manager::ManagerConfig deviceConfig =
                syncplayer::manager::ManagerConfig::load(deviceConfigPath, &deviceError);
            // 文件页直接展示 fileserver 的同步目录，避免与旧 library 目录混淆。
            deviceConfig.materialDir = config.root;
            deviceConfig.lightingDir = config.lightingRoot;
            if (!settings.value(QStringLiteral("device/register"), false).toBool()) {
                // 默认纯本地模式：只做设备页与进程托管，不向管理端注册。
                deviceConfig.managerHost.clear();
            }
            deviceService = std::make_unique<syncplayer::manager::ClientService>(
                std::move(deviceConfig));
            QString serviceError;
            if (!deviceService->start(&serviceError)) {
                std::fprintf(stderr, "[fileserver] device apps unavailable: %s\n",
                             serviceError.toUtf8().constData());
            }
            if (deviceService->config().webEnabled) {
                deviceWeb = std::make_unique<syncplayer::manager::ClientWebServer>(
                    *deviceService, deviceService->config());
                QString deviceWebError;
                if (!deviceWeb->start(&deviceWebError)) {
                    std::fprintf(stderr, "[fileserver] device web failed: %s\n",
                                 deviceWebError.toUtf8().constData());
                } else {
                    deviceWeb->setSyncProvider(
                        [&sync]() {
                            QJsonObject status = sync.status();
                            status.insert(QStringLiteral("revision"),
                                          sync.library().value(QStringLiteral("revision")));
                            return status;
                        },
                        [&sync]() { sync.syncNow(); });
                    std::fprintf(stdout, "[fileserver] device web=http://%s:%u/\n",
                                 deviceService->config().webBindAddress.toUtf8().constData(),
                                 static_cast<unsigned>(deviceWeb->port()));
                }
            }
        }
        std::fflush(stdout);
    }

    return QCoreApplication::exec();
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("sp_fileserver"));

    QString configPath = QStringLiteral("fileserver.ini");
    const QStringList arguments = app.arguments();
    for (int i = 1; i < arguments.size(); ++i) {
        if (arguments[i] == QLatin1String("--config") && i + 1 < arguments.size()) {
            configPath = arguments[i + 1];
        }
    }
    const QSettings settings(configPath, QSettings::IniFormat);

    const QString mode = setting(settings, "fileserver/mode", QStringLiteral("server"));
    const QString root = QDir::cleanPath(
        setting(settings, "fileserver/root", QStringLiteral("materials")));
    const QString pipeName =
        setting(settings, "fileserver/controlPipe",
                QString::fromLatin1(syncplayer::fileserver::control::kDefaultPipeName));
    const quint16 requestedPort = static_cast<quint16>(
        settings.value(QStringLiteral("fileserver/port"), 9900).toUInt());
    const QString udpBind = setting(settings, "control/udpBind", QStringLiteral("0.0.0.0"));
    const quint16 udpPort = static_cast<quint16>(
        settings.value(QStringLiteral("control/udpPort"), 9910).toUInt());
    const QString token = setting(settings, "control/token", QString());

    if (mode.compare(QLatin1String("client"), Qt::CaseInsensitive) == 0) {
        return runClient(settings, root, udpBind, udpPort, token);
    }
    return runServer(settings, root, pipeName, requestedPort, udpBind, udpPort, token);
}
