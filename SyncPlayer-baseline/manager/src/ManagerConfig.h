#pragma once

#include <QList>
#include <QString>

namespace syncplayer::manager {

// 一个被监视/启停的本地程序；支持任意 exe/可执行文件。
struct ManagedAppConfig {
    QString id;
    QString guid;  // 主播/分播的稳定身份标识
    QString name;
    QString path;
    QString arguments;
    QString workDir;
    bool autoStart = false;
    bool autoRestart = false;
};

// sp_manager 同时支持两种角色：manager（管理端）与 client（设备端）。
struct ManagerConfig {
    QString mode = QStringLiteral("manager");

    // ---- 管理端 ----
    QString bindAddress = QStringLiteral("0.0.0.0");
    quint16 httpPort = 9800;
    QString token;
    QString sharedRoot = QStringLiteral("shared");
    QString downloadRoot = QStringLiteral("downloads");
    QString dataDir = QStringLiteral("manager");

    // ---- 设备端 ----
    QString managerHost = QStringLiteral("127.0.0.1");
    quint16 managerPort = 9800;
    QString deviceId;
    QString deviceName;
    QString role;  // host / replica，用于 Web 页面显示
    int heartbeatMs = 2000;
    QString downloadDir = QStringLiteral("incoming");
    QString materialDir;  // 素材文件列表根目录
    QString lightingDir;  // 灯光文件列表根目录

    // 设备端 Web 页面（文件上传下载、软件升级、配置编辑）。
    bool webEnabled = true;
    QString webBindAddress = QStringLiteral("127.0.0.1");
    quint16 webPort = 9801;
    QString webRoot;
    QString webToken;

    // 实际加载的 ini 路径，供网页编辑配置。
    QString configPath;

    // 可配置多个被管理程序（ini 中的 [app-xxx] 分组）。
    QList<ManagedAppConfig> apps;

    static ManagerConfig load(const QString& iniPath, QString* error);
};

} // namespace syncplayer::manager
