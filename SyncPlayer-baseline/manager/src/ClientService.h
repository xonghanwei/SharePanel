#pragma once

#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QString>

#include <memory>

#include "HttpJsonClient.h"
#include "ManagerConfig.h"
#include "ProcessControl.h"

class QTimer;

namespace syncplayer::manager {

// 设备端：上报多个被管理程序的状态，执行启停/升级/文件上传下载命令。
class ClientService final : public QObject {
    Q_OBJECT

public:
    explicit ClientService(ManagerConfig config, QObject* parent = nullptr);
    ~ClientService() override;

    bool start(QString* error);
    void stop();

    const ManagerConfig& config() const noexcept { return config_; }
    const QList<ManagedAppConfig>& apps() const noexcept { return config_.apps; }
    ProcessStatus appStatus(const ManagedAppConfig& app) const;
    bool startApp(const QString& appId, QString* error);
    bool stopApp(const QString& appId, QString* error);
    bool restartApp(const QString& appId, QString* error);
    // 用本机已有升级包替换程序（网页端直接上传后调用）。
    bool upgradeAppLocal(const QString& appId, const QString& packagePath,
                         const QString& expectedSha, bool restart, QString* error,
                         QString* detail);
    // 重新加载 ini（网页修改配置后热应用）。
    bool reloadConfig(QString* error);

signals:
    void logMessage(const QString& text);
    void appsChanged();

private:
    void heartbeat();
    void checkAutoRestart();
    void executeCommand(const QJsonObject& command);
    void reportResult(const QString& commandId, bool ok, const QString& detail);
    const ManagedAppConfig* findApp(const QString& appId) const;
    // 有 host/replica 角色时，只自动拉起与角色对应的那个程序。
    bool isRoleActive(const ManagedAppConfig& app) const;
    // 角色切换：停掉其他程序，启动新角色对应程序。
    bool applyRole(const QString& role, QString* error);
    QJsonObject buildAppJson(const ManagedAppConfig& app) const;
    QString appVersion(const ManagedAppConfig& app) const;
    QString appSha256(const ManagedAppConfig& app) const;
    QString deviceId() const;
    QString executedPath() const;
    void log(const QString& text);
    void loadExecuted();
    void saveExecuted();

    ManagerConfig config_;
    HttpJsonClient http_;
    QTimer* heartbeatTimer_ = nullptr;
    QTimer* monitorTimer_ = nullptr;
    QSet<QString> executed_;
    QSet<QString> runningCommands_;
    bool heartbeatBusy_ = false;
    QMap<QString, qint64> lastStartMs_;
    mutable QMap<QString, QString> shaCache_;
};

} // namespace syncplayer::manager
