#include "ClientService.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QSysInfo>
#include <QTimer>

#include <cstdio>

namespace syncplayer::manager {

namespace {

QString platformName()
{
#if defined(Q_OS_WIN)
    return QStringLiteral("windows");
#elif defined(Q_OS_ANDROID)
    return QStringLiteral("android");
#elif defined(Q_OS_LINUX)
    return QStringLiteral("linux");
#else
    return QStringLiteral("desktop");
#endif
}

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

} // namespace

ClientService::ClientService(ManagerConfig config, QObject* parent)
    : QObject(parent)
    , config_(std::move(config))
    , http_(config_.managerHost, config_.managerPort, config_.token)
{
}

ClientService::~ClientService()
{
    stop();
}

bool ClientService::start(QString* error)
{
    if (config_.apps.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("未配置任何被管理程序（[app-xxx] 分组）");
        }
        return false;
    }
    QDir().mkpath(config_.downloadDir);
    loadExecuted();

    // managerHost 为空表示“纯本地设备页”：不向管理端注册，仅保留本机 Web 与进程托管。
    if (!config_.managerHost.trimmed().isEmpty()) {
        heartbeatTimer_ = new QTimer(this);
        heartbeatTimer_->setInterval(config_.heartbeatMs);
        connect(heartbeatTimer_, &QTimer::timeout, this, &ClientService::heartbeat);
        heartbeatTimer_->start();
    }

    monitorTimer_ = new QTimer(this);
    monitorTimer_->setInterval(3000);
    connect(monitorTimer_, &QTimer::timeout, this, &ClientService::checkAutoRestart);
    monitorTimer_->start();

    log(QStringLiteral("客户端启动：manager=%1:%2 device=%3 apps=%4")
            .arg(config_.managerHost)
            .arg(config_.managerPort)
            .arg(deviceId())
            .arg(config_.apps.size()));
    // 异步首次心跳，避免管理端不可达时阻塞本地 Web 页面启动。
    QTimer::singleShot(200, this, &ClientService::heartbeat);

    QTimer::singleShot(1000, this, [this] {
        for (const ManagedAppConfig& app : config_.apps) {
            if (!app.autoStart || !isRoleActive(app)) {
                continue;
            }
            QString startError;
            if (!startApp(app.id, &startError)) {
                log(QStringLiteral("自动启动 %1 失败: %2").arg(app.name, startError));
            }
        }
    });
    return true;
}

void ClientService::stop()
{
    if (heartbeatTimer_ != nullptr) {
        heartbeatTimer_->stop();
    }
    if (monitorTimer_ != nullptr) {
        monitorTimer_->stop();
    }
}

const ManagedAppConfig* ClientService::findApp(const QString& appId) const
{
    for (const ManagedAppConfig& app : config_.apps) {
        if (app.id == appId) {
            return &app;
        }
    }
    return nullptr;
}

bool ClientService::isRoleActive(const ManagedAppConfig& app) const
{
    const QString role = config_.role.trimmed().toLower();
    if (role != QLatin1String("host") && role != QLatin1String("replica")) {
        return true;
    }
    // 没有配置该角色的程序时不做限制，避免旧配置无法启动。
    const bool hasRoleApp = findApp(role) != nullptr;
    if (!hasRoleApp) {
        return true;
    }
    return app.id.compare(role, Qt::CaseInsensitive) == 0;
}

bool ClientService::applyRole(const QString& role, QString* error)
{
    const QString normalized = role.trimmed().toLower();
    if (normalized != QLatin1String("host") && normalized != QLatin1String("replica")) {
        if (error != nullptr) {
            *error = QStringLiteral("未知角色: %1").arg(role);
        }
        return false;
    }
    const ManagedAppConfig* target = findApp(normalized);
    if (target == nullptr) {
        if (error != nullptr) {
            *error = QStringLiteral("未配置 %1 程序（[app-%1]）").arg(normalized);
        }
        return false;
    }

    bool ok = true;
    for (const ManagedAppConfig& app : config_.apps) {
        if (app.id.compare(normalized, Qt::CaseInsensitive) == 0) {
            continue;
        }
        if (appStatus(app).running) {
            QString stopError;
            if (!stopApp(app.id, &stopError)) {
                ok = false;
                log(QStringLiteral("切换角色停止 %1 失败: %2").arg(app.name, stopError));
            }
        }
    }
    if (!appStatus(*target).running) {
        QString startError;
        if (!startApp(target->id, &startError)) {
            ok = false;
            if (error != nullptr) {
                *error = startError;
            }
        }
    }
    log(QStringLiteral("角色切换为 %1").arg(normalized));
    return ok;
}

ProcessStatus ClientService::appStatus(const ManagedAppConfig& app) const
{
    return ProcessControl::query(app.path, QFileInfo(app.path).fileName());
}

bool ClientService::startApp(const QString& appId, QString* error)
{
    const ManagedAppConfig* app = findApp(appId);
    if (app == nullptr) {
        if (error != nullptr) {
            *error = QStringLiteral("未知程序: %1").arg(appId);
        }
        return false;
    }
    if (appStatus(*app).running) {
        return true;
    }
    if (!ProcessControl::start(app->path, app->arguments, app->workDir, error)) {
        return false;
    }
    lastStartMs_.insert(appId, nowMs());
    log(QStringLiteral("已启动 %1").arg(app->name));
    emit appsChanged();
    return true;
}

bool ClientService::stopApp(const QString& appId, QString* error)
{
    const ManagedAppConfig* app = findApp(appId);
    if (app == nullptr) {
        if (error != nullptr) {
            *error = QStringLiteral("未知程序: %1").arg(appId);
        }
        return false;
    }
    if (!ProcessControl::stop(app->path, QFileInfo(app->path).fileName(), error)) {
        return false;
    }
    log(QStringLiteral("已停止 %1").arg(app->name));
    emit appsChanged();
    return true;
}

bool ClientService::restartApp(const QString& appId, QString* error)
{
    const ManagedAppConfig* app = findApp(appId);
    if (app == nullptr) {
        if (error != nullptr) {
            *error = QStringLiteral("未知程序: %1").arg(appId);
        }
        return false;
    }
    QString stopError;
    if (appStatus(*app).running && !ProcessControl::stop(app->path,
                                                         QFileInfo(app->path).fileName(),
                                                         &stopError)) {
        if (error != nullptr) {
            *error = stopError;
        }
        return false;
    }
    if (!ProcessControl::start(app->path, app->arguments, app->workDir, error)) {
        return false;
    }
    lastStartMs_.insert(appId, nowMs());
    log(QStringLiteral("已重启 %1").arg(app->name));
    emit appsChanged();
    return true;
}

bool ClientService::upgradeAppLocal(const QString& appId, const QString& packagePath,
                                    const QString& expectedSha, bool restart,
                                    QString* error, QString* detail)
{
    const ManagedAppConfig* app = findApp(appId);
    if (app == nullptr) {
        if (error != nullptr) {
            *error = QStringLiteral("未知程序: %1").arg(appId);
        }
        return false;
    }
    if (!QFileInfo::exists(packagePath)) {
        if (error != nullptr) {
            *error = QStringLiteral("升级包不存在: %1").arg(packagePath);
        }
        return false;
    }
    if (!expectedSha.isEmpty() && ProcessControl::sha256(packagePath) != expectedSha) {
        if (error != nullptr) {
            *error = QStringLiteral("升级包哈希校验失败");
        }
        return false;
    }
    const bool wasRunning = appStatus(*app).running;
    if (wasRunning) {
        ProcessControl::stop(app->path, QFileInfo(app->path).fileName(), error);
    }
    const QString backupDir =
        QDir(QFileInfo(app->path).absolutePath()).filePath(QStringLiteral("backup"));
    QDir().mkpath(backupDir);
    const QString backup = QDir(backupDir).filePath(
        QStringLiteral("%1.%2.bak")
            .arg(QFileInfo(app->path).fileName())
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMddHHmmss"))));
    QFile::remove(backup);
    QFile::copy(app->path, backup);
    QFile::remove(app->path);
    bool ok = QFile::rename(packagePath, app->path);
    if (!ok) {
        ok = QFile::copy(packagePath, app->path);
        if (ok) {
            QFile::remove(packagePath);
        }
    }
    if (!ok) {
        if (error != nullptr) {
            *error = QStringLiteral("替换程序失败（可能仍在运行）");
        }
        return false;
    }
    if (wasRunning || restart) {
        QString startError;
        if (!ProcessControl::start(app->path, app->arguments, app->workDir, &startError)) {
            if (error != nullptr) {
                *error = QStringLiteral("升级完成但启动失败: %1").arg(startError);
            }
            return false;
        }
    }
    if (detail != nullptr) {
        *detail = QStringLiteral("升级完成，备份: %1").arg(backup);
    }
    return true;
}

bool ClientService::reloadConfig(QString* error)
{
    if (config_.configPath.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("配置路径为空");
        }
        return false;
    }
    const QString previousRole = config_.role.trimmed().toLower();
    const ManagerConfig next = ManagerConfig::load(config_.configPath, error);
    if (error != nullptr && !error->isEmpty()) {
        return false;
    }
    config_ = next;
    http_.configure(config_.managerHost, config_.managerPort, config_.token);
    if (heartbeatTimer_ != nullptr) {
        heartbeatTimer_->setInterval(config_.heartbeatMs);
    }
    shaCache_.clear();
    lastStartMs_.clear();
    log(QStringLiteral("配置已重新加载：apps=%1").arg(config_.apps.size()));
    emit appsChanged();

    const QString nextRole = config_.role.trimmed().toLower();
    if (nextRole != previousRole) {
        if (!applyRole(nextRole, error)) {
            return false;
        }
    }
    heartbeat();
    return true;
}

void ClientService::checkAutoRestart()
{
    for (const ManagedAppConfig& app : config_.apps) {
        if (!app.autoRestart || !isRoleActive(app) || appStatus(app).running) {
            continue;
        }
        const qint64 last = lastStartMs_.value(app.id, 0);
        if (last != 0 && nowMs() - last < 5000) {
            continue;
        }
        QString error;
        if (!startApp(app.id, &error)) {
            lastStartMs_.insert(app.id, nowMs());
            log(QStringLiteral("自动拉起 %1 失败: %2").arg(app.name, error));
        }
    }
}

QString ClientService::deviceId() const
{
    if (!config_.deviceId.isEmpty()) {
        return config_.deviceId;
    }
    const QString unique = QString::fromLatin1(QSysInfo::machineUniqueId().toHex());
    if (!unique.isEmpty()) {
        return unique.left(32);
    }
    return QSysInfo::machineHostName();
}

QString ClientService::appVersion(const ManagedAppConfig& app) const
{
    return ProcessControl::fileVersion(app.path);
}

QString ClientService::appSha256(const ManagedAppConfig& app) const
{
    const QFileInfo info(app.path);
    const QString key =
        QStringLiteral("%1|%2|%3").arg(app.path).arg(info.size()).arg(info.lastModified().toMSecsSinceEpoch());
    if (shaCache_.contains(key)) {
        return shaCache_.value(key);
    }
    const QString digest = ProcessControl::sha256(app.path);
    shaCache_.insert(key, digest);
    return digest;
}

QJsonObject ClientService::buildAppJson(const ManagedAppConfig& app) const
{
    const ProcessStatus status = appStatus(app);
    QJsonObject object;
    object.insert(QStringLiteral("id"), app.id);
    object.insert(QStringLiteral("guid"), app.guid);
    object.insert(QStringLiteral("name"), app.name);
    object.insert(QStringLiteral("exePath"), app.path);
    object.insert(QStringLiteral("version"), appVersion(app));
    object.insert(QStringLiteral("sha256"), appSha256(app));
    object.insert(QStringLiteral("running"), status.running);
    object.insert(QStringLiteral("pid"), static_cast<double>(status.pid));
    return object;
}

void ClientService::heartbeat()
{
    if (heartbeatBusy_) {
        return;
    }
    heartbeatBusy_ = true;
    QJsonArray apps;
    for (const ManagedAppConfig& app : config_.apps) {
        apps.append(buildAppJson(app));
    }
    QJsonObject body;
    body.insert(QStringLiteral("deviceId"), deviceId());
    body.insert(QStringLiteral("hostname"), QSysInfo::machineHostName());
    body.insert(QStringLiteral("agentVersion"), QStringLiteral("1.0.0"));
    body.insert(QStringLiteral("platform"), platformName());
    body.insert(QStringLiteral("apps"), apps);

    const QJsonObject response =
        http_.postJson(QStringLiteral("/api/v1/client/heartbeat"), body, 4000);
    const QJsonArray commands = response.value(QStringLiteral("commands")).toArray();
    for (const QJsonValue& value : commands) {
        const QJsonObject command = value.toObject();
        const QString commandId = command.value(QStringLiteral("id")).toString();
        if (commandId.isEmpty() || executed_.contains(commandId) ||
            runningCommands_.contains(commandId)) {
            continue;
        }
        runningCommands_.insert(commandId);
        executeCommand(command);
        runningCommands_.remove(commandId);
        executed_.insert(commandId);
        saveExecuted();
    }
    heartbeatBusy_ = false;
}

void ClientService::executeCommand(const QJsonObject& command)
{
    const QString commandId = command.value(QStringLiteral("id")).toString();
    const QString type = command.value(QStringLiteral("type")).toString();
    const QJsonObject payload = command.value(QStringLiteral("payload")).toObject();
    const QString appId = payload.value(QStringLiteral("appId")).toString();

    QString error;
    bool ok = false;
    QString detail;

    if (type == QLatin1String("start")) {
        ok = startApp(appId, &error);
        detail = ok ? QStringLiteral("已启动") : error;
    } else if (type == QLatin1String("stop")) {
        ok = stopApp(appId, &error);
        detail = ok ? QStringLiteral("已停止") : error;
    } else if (type == QLatin1String("restart")) {
        ok = restartApp(appId, &error);
        detail = ok ? QStringLiteral("已重启") : error;
    } else if (type == QLatin1String("downloadFile")) {
        const QString remotePath = payload.value(QStringLiteral("remotePath")).toString();
        QString name = payload.value(QStringLiteral("name")).toString();
        if (name.isEmpty()) {
            name = QFileInfo(remotePath).fileName();
        }
        const QString base = QStringLiteral("downloads/%1/%2").arg(deviceId(), name);
        const QFileInfo info(remotePath);
        if (info.isFile()) {
            ok = http_.uploadFile(remotePath, base, &error);
        } else if (info.isDir()) {
            QDirIterator it(remotePath, QDir::Files, QDirIterator::Subdirectories);
            ok = true;
            while (it.hasNext()) {
                it.next();
                const QString relative = QDir(remotePath).relativeFilePath(it.filePath());
                if (!http_.uploadFile(it.filePath(), base + QLatin1Char('/') + relative,
                                      &error)) {
                    ok = false;
                    break;
                }
            }
        } else {
            error = QStringLiteral("路径不存在: %1").arg(remotePath);
        }
        detail = ok ? QStringLiteral("已上传到管理端 %1").arg(base) : error;
    } else if (type == QLatin1String("uploadFile")) {
        const QString source = payload.value(QStringLiteral("source")).toString();
        const QString targetPath = payload.value(QStringLiteral("targetPath")).toString();
        ok = http_.downloadFile(source, targetPath, &error);
        detail = ok ? QStringLiteral("已保存到 %1").arg(targetPath) : error;
    } else if (type == QLatin1String("upgrade")) {
        const QString source = payload.value(QStringLiteral("source")).toString();
        const QString expected = payload.value(QStringLiteral("sha256")).toString();
        const bool restart = payload.value(QStringLiteral("restart")).toBool(true);
        if (source.isEmpty()) {
            error = QStringLiteral("缺少升级包路径");
        } else {
            QDir().mkpath(config_.downloadDir);
            const QString temp = QDir(config_.downloadDir)
                                     .filePath(QStringLiteral(".update-%1")
                                                   .arg(QFileInfo(source).fileName()));
            QFile::remove(temp);
            if (!http_.downloadFile(source, temp, &error)) {
                ok = false;
            } else {
                QString upgradeDetail;
                ok = upgradeAppLocal(appId, temp, expected, restart, &error, &upgradeDetail);
                detail = ok ? upgradeDetail : error;
            }
        }
        if (detail.isEmpty()) {
            detail = error;
        }
    } else if (type == QLatin1String("rollback")) {
        const ManagedAppConfig* app = findApp(appId);
        if (app == nullptr) {
            error = QStringLiteral("未知程序: %1").arg(appId);
        } else {
            const QString backupDir = QDir(QFileInfo(app->path).absolutePath())
                                          .filePath(QStringLiteral("backup"));
            const QFileInfoList backups =
                QDir(backupDir).entryInfoList({QStringLiteral("*.bak")}, QDir::Files,
                                              QDir::Time);
            if (backups.isEmpty()) {
                error = QStringLiteral("没有可用备份");
            } else {
                const bool wasRunning = appStatus(*app).running;
                if (wasRunning) {
                    ProcessControl::stop(app->path, QFileInfo(app->path).fileName(), &error);
                }
                QFile::remove(app->path);
                ok = QFile::copy(backups.first().absoluteFilePath(), app->path);
                if (!ok) {
                    error = QStringLiteral("恢复备份失败");
                } else if (wasRunning) {
                    ok = ProcessControl::start(app->path, app->arguments, app->workDir,
                                               &error);
                }
                detail = ok ? QStringLiteral("已恢复 %1").arg(backups.first().fileName())
                            : error;
            }
        }
    } else {
        error = QStringLiteral("未知命令: %1").arg(type);
    }

    if (detail.isEmpty()) {
        detail = ok ? QStringLiteral("ok") : error;
    }
    log(QStringLiteral("命令 %1: %2").arg(type, detail));
    reportResult(commandId, ok, detail);
}

void ClientService::reportResult(const QString& commandId, bool ok, const QString& detail)
{
    QJsonObject body;
    body.insert(QStringLiteral("deviceId"), deviceId());
    body.insert(QStringLiteral("commandId"), commandId);
    body.insert(QStringLiteral("ok"), ok);
    body.insert(QStringLiteral("detail"), detail);
    http_.postJson(QStringLiteral("/api/v1/client/result"), body, 4000);
}

QString ClientService::executedPath() const
{
    return QDir(QCoreApplication::applicationDirPath())
        .filePath(QStringLiteral("client-executed-%1.json").arg(deviceId()));
}

void ClientService::loadExecuted()
{
    QFile file(executedPath());
    if (!file.open(QIODevice::ReadOnly)) {
        return;
    }
    for (const QJsonValue& value :
         QJsonDocument::fromJson(file.readAll()).array()) {
        const QString id = value.toString();
        if (!id.isEmpty()) {
            executed_.insert(id);
        }
    }
}

void ClientService::saveExecuted()
{
    QJsonArray array;
    int count = 0;
    for (auto it = executed_.constBegin(); it != executed_.constEnd() && count < 500;
         ++it, ++count) {
        array.append(*it);
    }
    QSaveFile file(executedPath());
    if (!file.open(QIODevice::WriteOnly)) {
        return;
    }
    file.write(QJsonDocument(array).toJson(QJsonDocument::Compact));
    file.commit();
}

void ClientService::log(const QString& text)
{
    std::fprintf(stdout, "[client] %s\n", text.toUtf8().constData());
    std::fflush(stdout);
    emit logMessage(text);
}

} // namespace syncplayer::manager
