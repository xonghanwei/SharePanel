#include "SharePanel/Runtime/ProcessWatchdog.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <vector>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTextStream>

#ifdef Q_OS_LINUX
#include <dirent.h>
#include <pthread.h>
#include <unistd.h>
#endif

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace sc {
namespace {

// The name of the watchdog thread. It shows up in the thread list of the
// process and lets a diagnostic tool tell the watchdog apart from the
// threads of the application.
const wchar_t* const kWatchdogThreadName = L"sharepanel-watchdog";

void nameCurrentThread() {
#ifdef Q_OS_WIN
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

qint64 monotonicMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

#ifdef Q_OS_LINUX
// Reads one line of a file of the /proc file system; an empty string means
// that the file could not be read.
QString readProcLine(const QString& path) {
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
QString describeLinuxThreads() {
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
        {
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
QString captureStacks() {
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

} // namespace

ProcessWatchdog::ProcessWatchdog(Options options, QObject* parent)
    : QObject(parent), options_(std::move(options)) {
    heartbeatTimer_.setInterval(std::max(100, options_.heartbeatMs));
    heartbeatTimer_.setTimerType(Qt::PreciseTimer);
    connect(&heartbeatTimer_, &QTimer::timeout, this, [this]() { heartbeat(); });
    lastHeartbeat_.store(monotonicMs());
}

ProcessWatchdog::~ProcessWatchdog() {
    stop();
}

qint64 ProcessWatchdog::nowMs() {
    return monotonicMs();
}

void ProcessWatchdog::heartbeat() {
    lastHeartbeat_.store(monotonicMs());
}

void ProcessWatchdog::start() {
    if (options_.timeoutMs <= 0 || thread_.joinable()) {
        return;
    }
    stopping_.store(false);
    lastHeartbeat_.store(monotonicMs());
    heartbeatTimer_.start();
    thread_ = std::thread([this]() { watchLoop(); });
}

void ProcessWatchdog::stop() {
    if (!thread_.joinable()) {
        heartbeatTimer_.stop();
        return;
    }
    stopping_.store(true);
    if (thread_.joinable()) {
        thread_.join();
    }
    heartbeatTimer_.stop();
}

void ProcessWatchdog::watchLoop() {
    nameCurrentThread();
    const qint64 timeout = options_.timeoutMs;
    const qint64 interval = std::max(100, options_.heartbeatMs / 2);
    while (!stopping_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(interval));
        if (stopping_.load()) {
            return;
        }
        const qint64 silence = nowMs() - lastHeartbeat_.load();
        if (silence <= timeout) {
            continue;
        }

        fired_.store(true);
        const QString reason =
            QStringLiteral("the event loop did not make progress for %1 ms")
                .arg(silence);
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

void ProcessWatchdog::writeDiagnosis(const QString& path, const QString& reason) {
    QString report;
    report += QStringLiteral("=== SharePanel watchdog ===\n");
    report += QStringLiteral("time: %1\n")
                  .arg(QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    report += QStringLiteral("pid: %1\n")
                  .arg(static_cast<qint64>(QCoreApplication::applicationPid()));
    report += QStringLiteral("reason: %1\n").arg(reason);

#ifdef Q_OS_LINUX
    report += QStringLiteral("threads:\n");
    report += describeLinuxThreads();
#else
    report += QStringLiteral("threads: the stack dump is only available on "
                             "linux through /proc\n");
#endif

    const QString stacks = captureStacks();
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

} // namespace sc
