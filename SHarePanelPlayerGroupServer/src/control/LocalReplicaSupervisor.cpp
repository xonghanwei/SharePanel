#include "control/LocalReplicaSupervisor.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTimer>

#include <cstdio>

namespace spgs::control {

LocalReplicaSupervisor::LocalReplicaSupervisor(LocalReplicaOptions options,
                                               QObject* parent)
    : QObject(parent), options_(std::move(options))
{
}

LocalReplicaSupervisor::~LocalReplicaSupervisor()
{
    stop();
}

bool LocalReplicaSupervisor::running() const
{
    return process_ && process_->state() != QProcess::NotRunning;
}

bool LocalReplicaSupervisor::start(std::string* error)
{
    if (!options_.enabled) {
        return true;
    }
    if (options_.account.empty() || options_.password.empty() ||
        options_.guid.empty()) {
        if (error) {
            *error = "local replica requires account, password and guid";
        }
        return false;
    }
    if (options_.executable.empty()) {
        const QString name = QStringLiteral("sharepanel-player")
#ifdef Q_OS_WIN
            + QStringLiteral(".exe")
#endif
            ;
        options_.executable = QDir(QCoreApplication::applicationDirPath())
                                  .filePath(name).toStdString();
    }
    const QString dir = QDir(QString::fromStdString(options_.dataRoot))
                            .filePath(QStringLiteral("replica/room-%1-%2")
                                          .arg(options_.roomId)
                                          .arg(options_.groupId));
    if (!QDir().mkpath(dir)) {
        if (error) *error = "cannot create local replica directory";
        return false;
    }
    configPath_ = QDir(dir).filePath(QStringLiteral("player.json"));
    logPath_ = QDir(dir).filePath(QStringLiteral("replica.log"));
    QJsonObject config;
    config.insert(QStringLiteral("centerHost"),
                  QString::fromStdString(options_.centerHost));
    config.insert(QStringLiteral("centerPort"),
                  static_cast<qint64>(options_.centerPort));
    config.insert(QStringLiteral("account"),
                  QString::fromStdString(options_.account));
    config.insert(QStringLiteral("password"),
                  QString::fromStdString(options_.password));
    config.insert(QStringLiteral("guid"),
                  QString::fromStdString(options_.guid));
    config.insert(QStringLiteral("name"),
                  QString::fromStdString(options_.name.empty()
                                             ? options_.guid
                                             : options_.name));
    config.insert(QStringLiteral("mediaRoot"),
                  QString::fromStdString(options_.mediaRoot));
    config.insert(QStringLiteral("preview"),
                  QString::fromStdString(options_.preview));
    config.insert(QStringLiteral("previewAllPlayers"),
                  options_.previewAllPlayers);
    config.insert(QStringLiteral("statusReportIntervalMs"), 2000);
    QFile configFile(configPath_);
    if (!configFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (error) *error = "cannot write local replica config";
        return false;
    }
    configFile.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    configFile.write(QJsonDocument(config).toJson(QJsonDocument::Indented));
    configFile.close();

    stopping_ = false;
    restartTimer_ = new QTimer(this);
    QObject::connect(restartTimer_, &QTimer::timeout, this, [this]() {
        restartTimer_->stop();
        if (!stopping_) {
            spawn();
        }
    });
    spawn();
    std::printf("[player-gs] group=%u local-replica enabled=1 guid=%s "
                "config=%s log=%s\n",
                options_.groupId, options_.guid.c_str(),
                configPath_.toUtf8().constData(),
                logPath_.toUtf8().constData());
    std::fflush(stdout);
    return true;
}

void LocalReplicaSupervisor::spawn()
{
    if (!process_) {
        process_ = new QProcess(this);
        QObject::connect(process_, &QProcess::finished, this,
                         [this](int, QProcess::ExitStatus) { onFinished(); });
        QObject::connect(process_,
                         static_cast<void (QProcess::*)(QProcess::ProcessError)>(
                             &QProcess::errorOccurred),
                         this, [this](QProcess::ProcessError) { onError(); });
    }
    QFile logFile(logPath_);
    if (logFile.open(QIODevice::Append | QIODevice::WriteOnly)) {
        process_->setStandardOutputFile(logFile.fileName(), QIODevice::Append);
        process_->setStandardErrorFile(logFile.fileName(), QIODevice::Append);
    }
    process_->start(QString::fromStdString(options_.executable),
                    {QStringLiteral("--config"), configPath_});
}

void LocalReplicaSupervisor::onFinished()
{
    if (stopping_) {
        return;
    }
    ++restarts_;
    std::printf("[player-gs] group=%u local-replica exited, restart=%d\n",
                options_.groupId, restarts_);
    std::fflush(stdout);
    if (restartTimer_) {
        restartTimer_->start(options_.restartDelayMs);
    }
}

void LocalReplicaSupervisor::onError()
{
    if (stopping_) {
        return;
    }
    ++restarts_;
    std::printf("[player-gs] group=%u local-replica start failed: %s\n",
                options_.groupId,
                process_ ? process_->errorString().toUtf8().constData() : "unknown");
    std::fflush(stdout);
    if (restartTimer_) {
        restartTimer_->start(options_.restartDelayMs);
    }
}

void LocalReplicaSupervisor::stop()
{
    stopping_ = true;
    if (restartTimer_) {
        restartTimer_->stop();
        restartTimer_->deleteLater();
        restartTimer_ = nullptr;
    }
    if (process_) {
        if (process_->state() != QProcess::NotRunning) {
            process_->terminate();
            if (!process_->waitForFinished(1500)) {
                process_->kill();
                process_->waitForFinished(1000);
            }
        }
        process_->deleteLater();
        process_ = nullptr;
    }
}

} // namespace spgs::control
