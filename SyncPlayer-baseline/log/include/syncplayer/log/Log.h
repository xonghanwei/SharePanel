#pragma once

#include <QMutex>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>

class QFile;
struct QMessageLogContext;

namespace syncplayer::log {

// 日志级别：三端统一，数值越大越严重。
enum class Level {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
};

QString levelName(Level level);
Level levelFromName(const QString& name, Level fallback = Level::Info);

// 一条日志记录：时间戳（毫秒）、级别、应用标识、模块、正文与代码位置。
struct Record {
    qint64 timestampMs = 0;
    Level level = Level::Info;
    QString app;
    QString module;
    QString message;
    QString file;
    int line = 0;
};

// 查询条件：时间区间、模块、最低级别、关键字，全部命中才算匹配。
struct Filter {
    Level minLevel = Level::Debug;
    QString module;
    qint64 sinceMs = 0;
    qint64 untilMs = 0;
    QString text;

    bool matches(const Record& record) const;
    bool isDefault() const;
};

// 统一日志中心：三端共用一个进程内实例，负责内存缓存、文件落盘、滚动与查询。
class Manager final : public QObject {
    Q_OBJECT

public:
    static Manager& instance();

    // 启动日志：创建目录并打开 <directory>/<appName>-<日期>.log。
    bool start(const QString& appName, const QString& directory, QString* error = nullptr);
    void stop();
    bool isRunning() const;
    QString appName() const;
    QString directory() const;
    QString currentFile() const;

    void setMinLevel(Level level);
    Level minLevel() const;
    void setMaxRecords(int maxRecords);
    int maxRecords() const;
    // 单个日志文件大小上限，超过后滚动为 .1/.2 ...（默认 8 MiB）。
    void setMaxFileBytes(qint64 bytes);

    void write(Level level, const QString& module, const QString& message,
               const QString& file = QString(), int line = 0);

    QVector<Record> records() const;
    QVector<Record> query(const Filter& filter) const;
    QStringList modules() const;
    void clearMemory();

signals:
    void recordAdded(const syncplayer::log::Record& record);

private:
    explicit Manager(QObject* parent = nullptr);
    ~Manager() override;

    bool openLocked(QString* error);
    void closeLocked();
    void rotateLocked();
    static void messageHandler(QtMsgType type, const QMessageLogContext& context,
                               const QString& message);

    mutable QMutex mutex_;
    QVector<Record> records_;
    QString appName_;
    QString directory_;
    QString currentFile_;
    QString currentDate_;
    qint64 fileBytes_ = 0;
    qint64 maxFileBytes_ = 8 * 1024 * 1024;
    Level minLevel_ = Level::Debug;
    int maxRecords_ = 5000;
    std::unique_ptr<QFile> file_;
    bool running_ = false;
};

// 便捷入口：等价于 Manager::instance().write(...)。
void write(Level level, const QString& module, const QString& message,
           const QString& file = QString(), int line = 0);

} // namespace syncplayer::log

Q_DECLARE_METATYPE(syncplayer::log::Record)

#define SP_LOG_DEBUG(module, text)                                                        \
    ::syncplayer::log::write(::syncplayer::log::Level::Debug, (module), (text),           \
                             QString::fromLatin1(__FILE__), __LINE__)
#define SP_LOG_INFO(module, text)                                                         \
    ::syncplayer::log::write(::syncplayer::log::Level::Info, (module), (text),            \
                             QString::fromLatin1(__FILE__), __LINE__)
#define SP_LOG_WARN(module, text)                                                         \
    ::syncplayer::log::write(::syncplayer::log::Level::Warn, (module), (text),            \
                             QString::fromLatin1(__FILE__), __LINE__)
#define SP_LOG_ERROR(module, text)                                                        \
    ::syncplayer::log::write(::syncplayer::log::Level::Error, (module), (text),           \
                             QString::fromLatin1(__FILE__), __LINE__)
