#include "ManagerConfig.h"

#include <QDir>
#include <QFileInfo>
#include <QSettings>

namespace syncplayer::manager {

ManagerConfig ManagerConfig::load(const QString& iniPath, QString* error)
{
    ManagerConfig config;
    if (!QFileInfo::exists(iniPath)) {
        if (error != nullptr) {
            *error = QStringLiteral("配置文件不存在: %1").arg(iniPath);
        }
        return config;
    }
    QSettings ini(iniPath, QSettings::IniFormat);
    ini.setIniCodec("UTF-8");

    config.mode =
        ini.value(QStringLiteral("manager/mode"), config.mode).toString().trimmed().toLower();
    config.bindAddress =
        ini.value(QStringLiteral("manager/bindAddress"), config.bindAddress).toString();
    config.httpPort = static_cast<quint16>(
        ini.value(QStringLiteral("manager/httpPort"), config.httpPort).toUInt());
    config.token = ini.value(QStringLiteral("manager/token"), config.token).toString();
    config.sharedRoot =
        ini.value(QStringLiteral("manager/sharedRoot"), config.sharedRoot).toString();
    config.downloadRoot =
        ini.value(QStringLiteral("manager/downloadRoot"), config.downloadRoot).toString();
    config.dataDir = ini.value(QStringLiteral("manager/dataDir"), config.dataDir).toString();

    config.managerHost =
        ini.value(QStringLiteral("client/managerHost"), config.managerHost).toString();
    config.managerPort = static_cast<quint16>(
        ini.value(QStringLiteral("client/managerPort"), config.managerPort).toUInt());
    config.token = ini.value(QStringLiteral("client/token"), config.token).toString();
    config.deviceId =
        ini.value(QStringLiteral("client/deviceId"), config.deviceId).toString().trimmed();
    config.deviceName =
        ini.value(QStringLiteral("client/deviceName"), config.deviceName).toString();
    config.heartbeatMs =
        ini.value(QStringLiteral("client/heartbeatMs"), config.heartbeatMs).toInt();
    config.downloadDir =
        ini.value(QStringLiteral("client/downloadDir"), config.downloadDir).toString();
    config.role = ini.value(QStringLiteral("client/role")).toString().trimmed();
    config.materialDir = ini.value(QStringLiteral("client/materialDir")).toString();
    config.lightingDir = ini.value(QStringLiteral("client/lightingDir")).toString();

    config.webEnabled = ini.value(QStringLiteral("web/enabled"), config.webEnabled).toBool();
    config.webBindAddress =
        ini.value(QStringLiteral("web/bindAddress"), config.webBindAddress).toString();
    config.webPort = static_cast<quint16>(
        ini.value(QStringLiteral("web/port"), config.webPort).toUInt());
    config.webRoot = ini.value(QStringLiteral("web/root"), config.webRoot).toString();
    config.webToken = ini.value(QStringLiteral("web/token"), config.webToken).toString();

    // 多程序配置：[app-<id>] 分组；也兼容旧的 [process] 单程序配置。
    for (const QString& group : ini.childGroups()) {
        if (!group.startsWith(QLatin1String("app-"))) {
            continue;
        }
        ManagedAppConfig app;
        app.id = group.mid(4);
        ini.beginGroup(group);
        app.guid = ini.value(QStringLiteral("guid")).toString().trimmed();
        app.name = ini.value(QStringLiteral("name"), app.id).toString();
        app.path = ini.value(QStringLiteral("path")).toString();
        app.arguments = ini.value(QStringLiteral("args")).toString();
        app.workDir = ini.value(QStringLiteral("workDir")).toString();
        app.autoStart = ini.value(QStringLiteral("autoStart"), false).toBool();
        app.autoRestart = ini.value(QStringLiteral("autoRestart"), false).toBool();
        ini.endGroup();
        if (!app.id.isEmpty() && !app.path.isEmpty()) {
            config.apps.append(app);
        }
    }
    if (config.apps.isEmpty()) {
        const QString legacyPath = ini.value(QStringLiteral("process/path")).toString();
        if (!legacyPath.isEmpty()) {
            ManagedAppConfig app;
            app.id = QStringLiteral("default");
            app.guid = ini.value(QStringLiteral("process/guid")).toString().trimmed();
            app.name = ini.value(QStringLiteral("process/name"), app.id).toString();
            app.path = legacyPath;
            app.arguments = ini.value(QStringLiteral("process/args")).toString();
            app.workDir = ini.value(QStringLiteral("process/workDir")).toString();
            app.autoStart = ini.value(QStringLiteral("process/autoStart"), false).toBool();
            app.autoRestart =
                ini.value(QStringLiteral("process/autoRestart"), false).toBool();
            config.apps.append(app);
        }
    }

    const QDir base(QFileInfo(iniPath).absolutePath());
    const auto resolve = [&base](QString& path) {
        if (path.isEmpty()) {
            return;
        }
        if (QDir::isRelativePath(path)) {
            path = base.filePath(path);
        }
        path = QDir::cleanPath(path);
    };
    resolve(config.sharedRoot);
    resolve(config.downloadRoot);
    resolve(config.dataDir);
    resolve(config.downloadDir);
    resolve(config.materialDir);
    resolve(config.lightingDir);
    resolve(config.webRoot);
    for (ManagedAppConfig& app : config.apps) {
        resolve(app.path);
        resolve(app.workDir);
    }
    if (config.webRoot.isEmpty()) {
        config.webRoot = config.downloadDir;
    }
    if (config.materialDir.isEmpty()) {
        config.materialDir = QDir(config.downloadDir).filePath(QStringLiteral("materials"));
    }
    if (config.lightingDir.isEmpty()) {
        config.lightingDir = QDir(config.downloadDir).filePath(QStringLiteral("lighting"));
    }
    config.configPath = QFileInfo(iniPath).absoluteFilePath();

    if (config.httpPort == 0) {
        config.httpPort = 9800;
    }
    if (config.managerPort == 0) {
        config.managerPort = 9800;
    }
    if (config.heartbeatMs < 500) {
        config.heartbeatMs = 500;
    }
    if (config.mode != QLatin1String("client")) {
        config.mode = QStringLiteral("manager");
    }
    return config;
}

} // namespace syncplayer::manager
