#pragma once

#include <atomic>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QStandardPaths>
#include <QString>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>

#ifdef Q_OS_LINUX
#include <dirent.h>
#include <pthread.h>
#include <unistd.h>
#endif

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace sc {
namespace detail {

inline qint64 monotonicMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline void nameWatchdogThread() {
#ifdef Q_OS_WIN
    const wchar_t* const kWatchdogThreadName = L"sharepanel-watchdog";
    using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    const auto setDescription = reinterpret_cast<SetThreadDescriptionFn>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"),
                       "SetThreadDescription"));
    if (setDescription) {
        setDescription(GetCurrentThread(), kWatchdogThreadName);
    }
#elif defined(Q_OS_LINUX)
    pthread_setname_np(pthread_self(), "sharepanel-watchdog");
#endif
}

#ifdef Q_OS_LINUX
inline QString readProcLine(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return {};
    }
    const QByteArray line = file.readLine().trimmed();
    file.close();
    return QString::fromUtf8(line);
}

// Collects the state of every thread of the process: the kernel function it
// waits in and its scheduling state. Both are readable without privileges.
inline QString describeLinuxThreads() {
    QString result;
    const QString taskPath = QStringLiteral("/proc/self/task");
    QDir taskDirectory(taskPath);
    if (!taskDirectory.exists()) {
        return result;
    }
    const QStringList entries =
        taskDirectory.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString& entry : entries) {
        const QString base = taskPath + QLatin1Char('/') + entry;
        const QString name = readProcLine(base + QStringLiteral("/comm"));
        const QString wchan = readProcLine(base + QStringLiteral("/wchan"));
        QString state;
        QFile status(base + QStringLiteral("/status"));
        if (status.open(QIODevice::ReadOnly | QIODevice::Text)) {
            while (!status.atEnd()) {
                const QByteArray line = status.readLine();
                if (line.startsWith("State:")) {
                    state = QString::fromUtf8(line.mid(6)).trimmed();
                    break;
                }
            }
            status.close();
        }
        result += QStringLiteral("  thread %1 name=%2 state=%3 wait=%4\n")
                      .arg(entry, name.isEmpty() ? QStringLiteral("?") : name,
                           state.isEmpty() ? QStringLiteral("?") : state,
                           wchan.isEmpty() ? QStringLiteral("?") : wchan);
    }
    return result;
}
#endif

// Runs a debugger that is able to print the stacks of all threads. It is
// optional: the summary of the watchdog is written either way.
inline QString captureStacks() {
    const QString debugger =
#ifdef Q_OS_WIN
        QStringLiteral("gdb.exe");
#else
        QStringLiteral("gdb");
#endif
    if (QFileInfo::exists(debugger) == false &&
        QStandardPaths::findExecutable(debugger).isEmpty()) {
        return {};
    }
    QProcess process;
    process.start(debugger,
                  {QStringLiteral("-p"),
                   QString::number(static_cast<qint64>(QCoreApplication::applicationPid())),
                   QStringLiteral("-batch"),
                   QStringLiteral("-ex"),
                   QStringLiteral("thread apply all bt")});
    if (!process.waitForStarted(3000)) {
        return {};
    }
    if (!process.waitForFinished(8000)) {
        process.kill();
        process.waitForFinished(1000);
        return {};
    }
    return QString::fromUtf8(process.readAllStandardOutput());
}

} // namespace detail

// Watches the event loop of the process from a thread that never takes a lock
// of the application.
//
// A server that gets stuck in its event loop keeps its pid and its listening
// socket: the exit code of the process never reports the failure. Clients see
// a connection that is established but that never answers, and the supervisor
// keeps considering the process alive.
//
// This watchdog notices that the event loop stopped making progress, writes
// a unified-log diagnosis line and the thread state, and ends the process so
// that the supervisor or the service manager can start a fresh one.
//
// The watchdog thread only reads an atomic counter and writes into the
// diagnosis file; it never takes a lock of the application. That is what
// keeps it alive when the application itself is stuck.
//
// Header-only so every server process can embed it without extra link targets.
class ProcessWatchdog final : public QObject {
public:
    struct Options {
        // How long the event loop may stay silent before the process is
        // considered stuck. Zero disables the watchdog.
        int timeoutMs = 30000;
        // How often the event loop reports that it is alive.
        int heartbeatMs = 1000;
        // Where the diagnosis is written to. An empty path writes it to the
        // standard error.
        QString dumpPath;
        // The exit code of the process when the watchdog fires.
        int exitCode = 70;
        // Server Chinese display name used for the unified-log timeout line.
        QString serverName;
        // Optional object name (process / thread / group id).
        QString object;
        // Called instead of ending the process. The tests use it to observe
        // the watchdog; an application leaves it empty.
        std::function<void()> onTimeout;
    };

    explicit ProcessWatchdog(Options options, QObject* parent = nullptr)
        : QObject(parent), options_(std::move(options)) {
        heartbeatTimer_.setInterval(std::max(100, options_.heartbeatMs));
        heartbeatTimer_.setTimerType(Qt::PreciseTimer);
        connect(&heartbeatTimer_, &QTimer::timeout, this, [this]() { heartbeat(); });
        lastHeartbeat_.store(detail::monotonicMs());
    }

    ~ProcessWatchdog() override { stop(); }

    // Starts the watchdog thread. The heartbeat timer is installed on the
    // event loop of the thread this object lives in, so a blocked event loop
    // stops reporting.
    void start() {
        if (options_.timeoutMs <= 0 || thread_.joinable()) {
            return;
        }
        stopping_.store(false);
        lastHeartbeat_.store(detail::monotonicMs());
        heartbeatTimer_.start();
        thread_ = std::thread([this]() { watchLoop(); });
    }

    // Stops the watchdog thread.
    void stop() {
        if (!thread_.joinable()) {
            heartbeatTimer_.stop();
            return;
        }
        stopping_.store(true);
        thread_.join();
        heartbeatTimer_.stop();
    }

    // True when the watchdog fired.
    bool fired() const { return fired_.load(); }

    // Reports that the event loop is alive. The watchdog installs a timer
    // that does this on its own; an application may call it as well.
    void heartbeat() { lastHeartbeat_.store(detail::monotonicMs()); }

    // Writes the diagnosis of the current process into the given file.
    static void writeDiagnosis(const QString& path, const QString& reason) {
        QString report;
        report += QStringLiteral("=== SharePanel watchdog ===\n");
        report += QStringLiteral("time: %1\n")
                      .arg(QDateTime::currentDateTime().toString(
                          QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")));
        report += QStringLiteral("pid: %1\n")
                      .arg(static_cast<qint64>(QCoreApplication::applicationPid()));
        report += QStringLiteral("reason: %1\n").arg(reason);

#ifdef Q_OS_LINUX
        report += QStringLiteral("threads:\n");
        report += detail::describeLinuxThreads();
#else
        report += QStringLiteral("threads: the stack dump is only available on "
                                 "linux through /proc\n");
#endif

        const QString stacks = detail::captureStacks();
        if (!stacks.isEmpty()) {
            report += QStringLiteral("stacks:\n");
            report += stacks;
        }

        if (path.isEmpty()) {
            const QByteArray utf8 = report.toUtf8();
            std::fwrite(utf8.constData(), 1, static_cast<std::size_t>(utf8.size()),
                        stderr);
            std::fflush(stderr);
            return;
        }
        const QFileInfo info(path);
        if (!info.absolutePath().isEmpty()) {
            QDir().mkpath(info.absolutePath());
        }
        QFile file(path);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
            file.write(report.toUtf8());
            file.close();
        }
    }

private:
    void watchLoop() {
        detail::nameWatchdogThread();
        const qint64 timeout = options_.timeoutMs;
        const qint64 interval = std::max(100, options_.heartbeatMs / 2);
        while (!stopping_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(interval));
            if (stopping_.load()) {
                return;
            }
            const qint64 silence = detail::monotonicMs() - lastHeartbeat_.load();
            if (silence <= timeout) {
                continue;
            }

            fired_.store(true);
            const QString reason =
                QStringLiteral("the event loop did not make progress for %1 ms")
                    .arg(silence);
            writeUnifiedTimeout(reason);
            writeDiagnosis(options_.dumpPath, reason);

            if (options_.onTimeout) {
                // The caller decides what happens; the tests use this to observe
                // the watchdog without ending the process.
                options_.onTimeout();
                return;
            }

            // The process cannot be trusted any more: the event loop may hold
            // locks that the exit path needs. The supervisor or the service
            // manager starts a fresh one.
            std::_Exit(options_.exitCode);
        }
    }

    void writeUnifiedTimeout(const QString& reason) const {
        QJsonObject entry;
        entry.insert(QStringLiteral("timestamp"),
                     QDateTime::currentDateTime().toString(
                         QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")));
        const QString server = options_.serverName.isEmpty()
            ? QString::fromUtf8(qgetenv("SHAREPANEL_SUPERVISOR_PROCESS"))
            : options_.serverName;
        entry.insert(QStringLiteral("server"),
                     server.isEmpty() ? QStringLiteral("未知服务器") : server);
        if (!options_.object.trimmed().isEmpty()) {
            entry.insert(QStringLiteral("object"), options_.object.trimmed());
        }
        entry.insert(QStringLiteral("event"), QStringLiteral("watchdog.timeout"));
        entry.insert(QStringLiteral("type"), QStringLiteral("ERROR"));
        entry.insert(QStringLiteral("message"), reason);
        const QByteArray line =
            QJsonDocument(entry).toJson(QJsonDocument::Compact) + QByteArrayLiteral("\n");
        std::fwrite(line.constData(), 1, static_cast<std::size_t>(line.size()), stderr);
        std::fflush(stderr);
    }

    Options options_;
    std::atomic<qint64> lastHeartbeat_{0};
    std::atomic<bool> fired_{false};
    std::atomic<bool> stopping_{false};
    std::thread thread_;
    QTimer heartbeatTimer_;
};

} // namespace sc
