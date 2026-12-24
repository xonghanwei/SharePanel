#include "syncplayer/log/Log.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutexLocker>

#include <cstdio>

namespace syncplayer::log {
namespace {

constexpr int kRotateKeep = 5;

QString formatLine(const Record& record)
{
    const QDateTime time = QDateTime::fromMSecsSinceEpoch(record.timestampMs);
    return QStringLiteral("%1 [%2] [%3] %4")
        .arg(time.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")),
             levelName(record.level), record.module, record.message);
}

} // namespace

QString levelName(Level level)
{
    switch (level) {
    case Level::Debug:
        return QStringLiteral("DEBUG");
    case Level::Info:
        return QStringLiteral("INFO");
    case Level::Warn:
        return QStringLiteral("WARN");
    case Level::Error:
        return QStringLiteral("ERROR");
    }
    return QStringLiteral("INFO");
}

Level levelFromName(const QString& name, Level fallback)
{
    const QString normalized = name.trimmed().toLower();
    if (normalized == QStringLiteral("debug")) {
        return Level::Debug;
    }
    if (normalized == QStringLiteral("info")) {
        return Level::Info;
    }
    if (normalized == QStringLiteral("warn") || normalized == QStringLiteral("warning")) {
        return Level::Warn;
    }
    if (normalized == QStringLiteral("error")) {
        return Level::Error;
    }
    return fallback;
}

bool Filter::matches(const Record& record) const
{
    if (record.level < minLevel) {
        return false;
    }
    if (!module.isEmpty() && record.module.compare(module, Qt::CaseInsensitive) != 0) {
        return false;
    }
    if (sinceMs > 0 && record.timestampMs < sinceMs) {
        return false;
    }
    if (untilMs > 0 && record.timestampMs > untilMs) {
        return false;
    }
    if (!text.isEmpty() &&
        !record.message.contains(text, Qt::CaseInsensitive) &&
        !record.module.contains(text, Qt::CaseInsensitive)) {
        return false;
    }
    return true;
}

bool Filter::isDefault() const
{
    return minLevel == Level::Debug && module.isEmpty() && sinceMs <= 0 && untilMs <= 0 &&
        text.isEmpty();
}

Manager& Manager::instance()
{
    static Manager manager;
    return manager;
}

Manager::Manager(QObject* parent)
    : QObject(parent)
{
    qRegisterMetaType<syncplayer::log::Record>("syncplayer::log::Record");
}

Manager::~Manager()
{
    stop();
}

bool Manager::start(const QString& appName, const QString& directory, QString* error)
{
    QMutexLocker locker(&mutex_);
    appName_ = appName.isEmpty() ? QStringLiteral("app") : appName;
    directory_ = QDir::cleanPath(directory);
    if (!QDir().mkpath(directory_)) {
        if (error != nullptr) {
            *error = QStringLiteral("无法创建日志目录: %1").arg(directory_);
        }
        return false;
    }
    running_ = true;
    if (!openLocked(error)) {
        running_ = false;
        return false;
    }
    // 接管 Qt 自身的 qDebug/qInfo/qWarning/qCritical，避免运行时信息只落在控制台。
    static bool installed = false;
    if (!installed) {
        qInstallMessageHandler(&Manager::messageHandler);
        installed = true;
    }
    locker.unlock();
    write(Level::Info, QStringLiteral("Log"),
          QStringLiteral("日志系统启动：%1，目录 %2").arg(appName_, directory_));
    return true;
}

void Manager::stop()
{
    QMutexLocker locker(&mutex_);
    if (!running_ && file_ == nullptr) {
        return;
    }
    if (file_ != nullptr) {
        const QString line = QStringLiteral("%1 [INFO] [Log] 日志系统停止\n")
                                 .arg(QDateTime::currentDateTime().toString(
                                     QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")));
        (void)file_->write(line.toUtf8());
        file_->flush();
    }
    closeLocked();
    running_ = false;
}

bool Manager::isRunning() const
{
    QMutexLocker locker(&mutex_);
    return running_;
}

QString Manager::appName() const
{
    QMutexLocker locker(&mutex_);
    return appName_;
}

QString Manager::directory() const
{
    QMutexLocker locker(&mutex_);
    return directory_;
}

QString Manager::currentFile() const
{
    QMutexLocker locker(&mutex_);
    return currentFile_;
}

void Manager::setMinLevel(Level level)
{
    QMutexLocker locker(&mutex_);
    minLevel_ = level;
}

Level Manager::minLevel() const
{
    QMutexLocker locker(&mutex_);
    return minLevel_;
}

void Manager::setMaxRecords(int maxRecords)
{
    QMutexLocker locker(&mutex_);
    maxRecords_ = maxRecords > 0 ? maxRecords : 1;
    if (records_.size() > maxRecords_) {
        records_.remove(0, records_.size() - maxRecords_);
    }
}

int Manager::maxRecords() const
{
    QMutexLocker locker(&mutex_);
    return maxRecords_;
}

void Manager::setMaxFileBytes(qint64 bytes)
{
    QMutexLocker locker(&mutex_);
    maxFileBytes_ = bytes > 1024 ? bytes : 1024;
}

void Manager::write(Level level, const QString& module, const QString& message,
                    const QString& file, int line)
{
    Record record;
    record.timestampMs = QDateTime::currentMSecsSinceEpoch();
    record.level = level;
    record.module = module.isEmpty() ? QStringLiteral("General") : module;
    record.message = message;
    record.file = file;
    record.line = line;

    {
        QMutexLocker locker(&mutex_);
        record.app = appName_;
        if (level < minLevel_) {
            return;
        }
        records_.append(record);
        if (records_.size() > maxRecords_) {
            records_.remove(0, records_.size() - maxRecords_);
        }

        if (running_ && file_ != nullptr) {
            const QString date = QDateTime::fromMSecsSinceEpoch(record.timestampMs)
                                     .toString(QStringLiteral("yyyyMMdd"));
            if (date != currentDate_) {
                closeLocked();
                if (!openLocked(nullptr)) {
                    return;
                }
            }
            const QByteArray bytes = (formatLine(record) + QLatin1Char('\n')).toUtf8();
            if (file_->write(bytes) < 0) {
                return;
            }
            file_->flush();
            fileBytes_ += bytes.size();
            if (fileBytes_ > maxFileBytes_) {
                rotateLocked();
            }
        }
    }
    emit recordAdded(record);
}

QVector<Record> Manager::records() const
{
    QMutexLocker locker(&mutex_);
    return records_;
}

QVector<Record> Manager::query(const Filter& filter) const
{
    QMutexLocker locker(&mutex_);
    QVector<Record> result;
    result.reserve(records_.size());
    for (const Record& record : records_) {
        if (filter.matches(record)) {
            result.append(record);
        }
    }
    return result;
}

QStringList Manager::modules() const
{
    QMutexLocker locker(&mutex_);
    QStringList result;
    for (const Record& record : records_) {
        if (!result.contains(record.module)) {
            result.append(record.module);
        }
    }
    result.sort(Qt::CaseInsensitive);
    return result;
}

void Manager::clearMemory()
{
    QMutexLocker locker(&mutex_);
    records_.clear();
}

bool Manager::openLocked(QString* error)
{
    closeLocked();
    currentDate_ = QDate::currentDate().toString(QStringLiteral("yyyyMMdd"));
    // 文件名带进程号：多实例（多个主播/分播）同时运行时各自独立写日志，避免行交错。
    const qint64 pid = QCoreApplication::applicationPid();
    currentFile_ = QDir(directory_).filePath(
        QStringLiteral("%1-%2-%3.log").arg(appName_, currentDate_).arg(pid));
    auto file = std::make_unique<QFile>(currentFile_);
    if (!file->open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        if (error != nullptr) {
            *error = QStringLiteral("无法打开日志文件: %1").arg(currentFile_);
        }
        currentFile_.clear();
        return false;
    }
    fileBytes_ = file->size();
    file_ = std::move(file);
    return true;
}

void Manager::closeLocked()
{
    if (file_ != nullptr) {
        file_->flush();
        file_->close();
        file_.reset();
    }
    fileBytes_ = 0;
}

void Manager::rotateLocked()
{
    if (currentFile_.isEmpty()) {
        return;
    }
    closeLocked();
    // 依次后移：.4 -> .5、.3 -> .4 ...，然后把当前文件归档为 .1
    QFile::remove(QStringLiteral("%1.%2").arg(currentFile_).arg(kRotateKeep));
    for (int index = kRotateKeep - 1; index >= 1; --index) {
        const QString from = QStringLiteral("%1.%2").arg(currentFile_).arg(index);
        const QString to = QStringLiteral("%1.%2").arg(currentFile_).arg(index + 1);
        if (QFile::exists(from)) {
            QFile::remove(to);
            QFile::rename(from, to);
        }
    }
    QFile::rename(currentFile_, QStringLiteral("%1.1").arg(currentFile_));
    (void)openLocked(nullptr);
}

void Manager::messageHandler(QtMsgType type, const QMessageLogContext& context,
                             const QString& message)
{
    Level level = Level::Info;
    switch (type) {
    case QtDebugMsg:
        level = Level::Debug;
        break;
    case QtInfoMsg:
        level = Level::Info;
        break;
    case QtWarningMsg:
        level = Level::Warn;
        break;
    case QtCriticalMsg:
    case QtFatalMsg:
        level = Level::Error;
        break;
    }

    const QString file = context.file == nullptr
        ? QString()
        : QString::fromUtf8(context.file);
    if (Manager::instance().isRunning()) {
        Manager::instance().write(level, QStringLiteral("Qt"), message, file, context.line);
    } else {
        // 日志尚未启动（例如命令行参数解析阶段）时保留控制台输出。
        const QByteArray line = QStringLiteral("[%1] %2\n").arg(levelName(level), message)
                                    .toUtf8();
        std::fwrite(line.constData(), 1, static_cast<std::size_t>(line.size()), stderr);
        std::fflush(stderr);
    }
}

void write(Level level, const QString& module, const QString& message,
           const QString& file, int line)
{
    Manager::instance().write(level, module, message, file, line);
}

} // namespace syncplayer::log
