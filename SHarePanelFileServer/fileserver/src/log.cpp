#include "log.h"

#include "SharePanel/Logging/LogForwarder.h"
#include "SharePanel/Logging/UnifiedLog.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMutex>
#include <QMutexLocker>
#include <QSet>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {

QMutex g_mutex;
bool g_verbose = false;
bool g_json = false;
FILE *g_sink = nullptr; // 非空表示写入该文件
QString g_sinkPath;
qint64 g_sinkBytes = 0; // 当前文件已写字节数（含启动时的既有内容）
qint64 g_maxSize = 0;   // 0 表示不轮转
int g_maxFiles = 5;     // 含当前文件的总份数
QStringList g_fieldFilter;
QSet<QString> g_fieldSet; // 为空表示不裁剪 JSON 事件字段
Log::Sink g_handler;      // 宿主自定义接收器（DLL 场景），非空时接管控制台输出

// Web 日志面板用的环形缓冲
QString stamp();
QVector<Log::Entry> g_ring;
int g_ringCapacity = 2000;
qint64 g_ringSeq = 0;

void appendRingLocked(Log::Level level, const QString &scope, const QString &text)
{
    Log::Entry entry;
    entry.seq = ++g_ringSeq;
    entry.ts = stamp();
    switch (level) {
    case Log::Level::Info:
        entry.level = QStringLiteral("info");
        break;
    case Log::Level::Warn:
        entry.level = QStringLiteral("warn");
        break;
    case Log::Level::Error:
        entry.level = QStringLiteral("error");
        break;
    case Log::Level::Debug:
        entry.level = QStringLiteral("debug");
        break;
    }
    entry.scope = scope;
    entry.text = text;
    g_ring.append(entry);
    if (g_ring.size() > g_ringCapacity)
        g_ring.remove(0, g_ring.size() - g_ringCapacity);
    sc::logging::LogForwarder::enqueue(sc::logging::makeUnifiedLog(
        QStringLiteral("文件服务器"), QStringLiteral("file.log"), entry.level,
        entry.text, entry.scope,
        QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd ")) + entry.ts));
}

QString rotatedPath(const QString &base, int index)
{
    return base + QLatin1Char('.') + QString::number(index);
}

/** 以追加方式打开 path，并把既有大小计入 g_sinkBytes；失败时给出 error */
bool openSinkLocked(const QString &path, QString *error)
{
    // 服务/守护进程的日志目录可能还不存在（如 exe 同级的 logs/），先按需创建。
    const QString dir = QFileInfo(path).absolutePath();
    if (!dir.isEmpty())
        QDir().mkpath(dir);

    // Windows 的 fopen 走 ANSI 代码页，中文路径会失败；这里统一用宽字符版本。
#ifdef Q_OS_WIN
    FILE *file = _wfopen(reinterpret_cast<const wchar_t *>(path.utf16()), L"ab");
#else
    FILE *file = fopen(path.toUtf8().constData(), "ab");
#endif
    if (!file) {
        if (error)
            *error = QStringLiteral("无法打开日志文件：%1").arg(path);
        return false;
    }
    g_sink = file;
    g_sinkPath = path;
    g_sinkBytes = QFileInfo(path).size();
    return true;
}

/** 关闭当前文件并按「base → base.1 → …」滚动；超出份数的旧文件被删除 */
void rotateLocked()
{
    if (g_sink) {
        fclose(g_sink);
        g_sink = nullptr;
    }
    const QString base = g_sinkPath;
    if (g_maxFiles <= 1) {
        QFile::remove(base);
    } else {
        QFile::remove(rotatedPath(base, g_maxFiles - 1));
        for (int index = g_maxFiles - 2; index >= 1; --index) {
            const QString from = rotatedPath(base, index);
            if (!QFile::exists(from))
                continue;
            const QString to = rotatedPath(base, index + 1);
            QFile::remove(to);
            QFile::rename(from, to);
        }
        QFile::remove(rotatedPath(base, 1));
        if (QFile::exists(base))
            QFile::rename(base, rotatedPath(base, 1));
    }
    g_sinkBytes = 0;
    QString ignored;
    openSinkLocked(base, &ignored);
    if (!g_sink)
        g_sinkPath.clear(); // 轮转后无法重开：退化为控制台输出
}


QString stamp()
{
    return QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss.zzz"));
}

QString isoTimestamp()
{
    return QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
}

QString levelName(Log::Level level)
{
    switch (level) {
    case Log::Level::Info:
        return QStringLiteral("info");
    case Log::Level::Warn:
        return QStringLiteral("warn");
    case Log::Level::Error:
        return QStringLiteral("error");
    case Log::Level::Debug:
        return QStringLiteral("debug");
    }
    return QStringLiteral("info");
}

QString compose(const QString &scope, const QString &text)
{
    QString line = QStringLiteral("[%1]").arg(stamp());
    if (!scope.isEmpty())
        line += QStringLiteral(" [%1]").arg(scope);
    line += QLatin1Char(' ');
    line += text;
    return line;
}

QJsonObject baseObject(Log::Level level, const QString &scope)
{
    QJsonObject object;
    object.insert(QStringLiteral("ts"), isoTimestamp());
    object.insert(QStringLiteral("level"), levelName(level));
    if (!scope.isEmpty())
        object.insert(QStringLiteral("scope"), scope);
    return object;
}

QString toJsonLine(const QJsonObject &object)
{
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

void emitLine(const QString &line, bool toStderr)
{
    QMutexLocker locker(&g_mutex);
    const QByteArray bytes = line.toUtf8();
    if (g_sink && g_maxSize > 0) {
        const qint64 need = static_cast<qint64>(bytes.size()) + 1;
        // 按整行轮转：当前文件非空且再写会超限时才滚动，保证不会切断一行。
        if (g_sinkBytes > 0 && g_sinkBytes + need > g_maxSize)
            rotateLocked();
    }
    FILE *stream = g_sink ? g_sink : (toStderr ? stderr : stdout);
    fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), stream);
    fputc('\n', stream);
    fflush(stream);
    if (g_sink)
        g_sinkBytes += static_cast<qint64>(bytes.size()) + 1;
}

} // namespace

namespace Log {

void setupConsole()
{
#ifdef Q_OS_WIN
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
}

void setVerbose(bool enabled)
{
    QMutexLocker locker(&g_mutex);
    g_verbose = enabled;
}

bool verbose()
{
    QMutexLocker locker(&g_mutex);
    return g_verbose;
}

void setJson(bool enabled)
{
    QMutexLocker locker(&g_mutex);
    g_json = enabled;
}

bool json()
{
    QMutexLocker locker(&g_mutex);
    return g_json;
}

void setSink(Sink sink)
{
    QMutexLocker locker(&g_mutex);
    g_handler = std::move(sink);
}

bool setLogFile(const QString &path, qint64 maxSize, int maxFiles, QString *error)
{
    QMutexLocker locker(&g_mutex);
    if (g_sink) {
        fclose(g_sink);
        g_sink = nullptr;
    }
    g_sinkPath.clear();
    g_sinkBytes = 0;
    g_maxSize = qMax<qint64>(0, maxSize);
    g_maxFiles = qBound(1, maxFiles, 1000);
    if (path.isEmpty())
        return true;

    if (!openSinkLocked(path, error))
        return false;
    // 既有文件已到上限：启动即滚动，避免 daemon 重启后无限增长。
    if (g_maxSize > 0 && g_sinkBytes >= g_maxSize)
        rotateLocked();
    return true;
}

QString logFile()
{
    QMutexLocker locker(&g_mutex);
    return g_sinkPath;
}

qint64 logMaxSize()
{
    QMutexLocker locker(&g_mutex);
    return g_maxSize;
}

int logMaxFiles()
{
    QMutexLocker locker(&g_mutex);
    return g_maxFiles;
}

void setFieldFilter(const QStringList &fields)
{
    QMutexLocker locker(&g_mutex);
    g_fieldFilter.clear();
    g_fieldSet.clear();
    for (const QString &field : fields) {
        const QString name = field.trimmed().toLower();
        if (name.isEmpty() || g_fieldSet.contains(name))
            continue;
        g_fieldFilter.append(name);
        g_fieldSet.insert(name);
    }
}

QStringList fieldFilter()
{
    QMutexLocker locker(&g_mutex);
    return g_fieldFilter;
}

QString listenerScope()
{
    return QStringLiteral("L");
}

QString sessionScope(const QString &sessionId)
{
    QString tag = sessionId;
    const int dash = tag.lastIndexOf(QLatin1Char('-'));
    if (dash >= 0)
        tag = tag.mid(dash + 1);
    if (tag.isEmpty())
        tag = QStringLiteral("unknown");
    return QStringLiteral("S:%1").arg(tag);
}

QString taskScope(int index)
{
    return QStringLiteral("T:%1").arg(index, 2, 10, QLatin1Char('0'));
}

void write(Level level, const QString &scope, const QString &text)
{    if (level == Level::Debug && !verbose())
        return;

    QString body = text;
    bool toStderr = false;
    switch (level) {
    case Level::Info:
        break;
    case Level::Warn:
        body = QStringLiteral("警告：%1").arg(text);
        break;
    case Level::Error:
        body = QStringLiteral("错误：%1").arg(text);
        toStderr = true;
        break;
    case Level::Debug:
        body = QStringLiteral("DEBUG: %1").arg(text);
        toStderr = true;
        break;
    }

    bool useJson = false;
    bool hasFileSink = false;
    Sink handler;
    {
        QMutexLocker locker(&g_mutex);
        useJson = g_json;
        hasFileSink = g_sink != nullptr;
        handler = g_handler;
        appendRingLocked(level, scope, text);
    }
    // 宿主装了接收器且没开文件日志时，整条交给宿主，不再写控制台。
    if (handler && !hasFileSink) {
        handler(level, scope, text);
        return;
    }
    if (useJson) {
        QJsonObject object = baseObject(level, scope);
        object.insert(QStringLiteral("msg"), text);
        emitLine(toJsonLine(object), toStderr);
    } else {
        emitLine(compose(scope, body), toStderr);
    }
}

void info(const QString &scope, const QString &text)
{
    write(Level::Info, scope, text);
}

void warn(const QString &scope, const QString &text)
{
    write(Level::Warn, scope, text);
}

void error(const QString &scope, const QString &text)
{
    write(Level::Error, scope, text);
}

void debug(const QString &scope, const QString &text)
{
    write(Level::Debug, scope, text);
}

void event(const QString &scope, const QString &name, const QJsonObject &fields,
           const QString &text)
{
    bool useJson = false;
    QSet<QString> filter;
    {
        QMutexLocker locker(&g_mutex);
        useJson = g_json;
        filter = g_fieldSet;
        appendRingLocked(Level::Info, scope, text);
    }
    if (!useJson) {
        emitLine(compose(scope, text), false);
        return;
    }

    QJsonObject object = fields;
    // 字段白名单只裁剪业务字段；event/ts/level/scope 是消费方定位事件的最小集合。
    if (!filter.isEmpty()) {
        const QStringList keys = object.keys();
        for (const QString &key : keys) {
            if (key == QLatin1String("event") || key == QLatin1String("ts")
                || key == QLatin1String("level") || key == QLatin1String("scope"))
                continue;
            if (!filter.contains(key))
                object.remove(key);
        }
    }
    object.insert(QStringLiteral("event"), name);
    object.insert(QStringLiteral("ts"), isoTimestamp());
    object.insert(QStringLiteral("level"), QStringLiteral("info"));
    if (!scope.isEmpty())
        object.insert(QStringLiteral("scope"), scope);
    emitLine(toJsonLine(object), false);
}

void progress(const QString &scope, const QString &text)
{
    QMutexLocker locker(&g_mutex);
    if (g_json || g_sink)
        return;
    const QByteArray bytes = compose(scope, text).toUtf8();
    fputc('\r', stdout);
    fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), stdout);
    fflush(stdout);
}

void progressEnd()
{
    QMutexLocker locker(&g_mutex);
    if (g_json || g_sink)
        return;
    fputc('\n', stdout);
    fflush(stdout);
}

void setRingCapacity(int capacity)
{
    QMutexLocker locker(&g_mutex);
    g_ringCapacity = qBound(100, capacity, 20000);
    if (g_ring.size() > g_ringCapacity)
        g_ring.remove(0, g_ring.size() - g_ringCapacity);
}

QVector<Entry> recent(qint64 since, int limit)
{
    QMutexLocker locker(&g_mutex);
    QVector<Entry> result;
    for (const Entry &entry : g_ring) {
        if (entry.seq <= since)
            continue;
        result.append(entry);
    }
    if (limit > 0 && result.size() > limit)
        result = result.mid(result.size() - limit);
    return result;
}

qint64 lastSeq()
{
    QMutexLocker locker(&g_mutex);
    return g_ringSeq;
}

} // namespace Log
