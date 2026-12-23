#include "process_watchdog_tests.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

#include <QCoreApplication>
#include <QEventLoop>
#include <QFile>
#include <QString>

#include "SharePanel/Runtime/ProcessWatchdog.h"

namespace sc::tests {
namespace {

// The watchdog notices that the event loop stopped making progress. The test
// blocks the event loop of the thread that owns the watchdog, which is exactly
// what a stuck group server does.
void testWatchdogFiresWhenTheEventLoopIsStuck() {
    std::filesystem::path directory =
        std::filesystem::temp_directory_path() / "sharepanel_watchdog_test";
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    const QString dumpPath =
        QString::fromStdString((directory / "diagnosis.txt").string());

    std::atomic<bool> fired{false};
    ProcessWatchdog::Options options;
    options.timeoutMs = 300;
    options.heartbeatMs = 50;
    options.dumpPath = dumpPath;
    options.onTimeout = [&fired]() { fired.store(true); };

    ProcessWatchdog watchdog(options);
    watchdog.start();

    // The event loop of this thread is blocked: the heartbeat timer cannot
    // run, the watchdog has to notice it.
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    watchdog.stop();

    assert(fired.load());
    assert(watchdog.fired());

    // The diagnosis has to name the reason and the state of the process.
    QFile file(dumpPath);
    assert(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString report = QString::fromUtf8(file.readAll());
    file.close();
    assert(report.contains(QStringLiteral("event loop did not make progress")));
    assert(report.contains(QStringLiteral("reason")));
    assert(report.contains(QStringLiteral("pid")));

    std::filesystem::remove_all(directory);
}

// A healthy event loop keeps the watchdog quiet.
void testWatchdogStaysQuietWhileTheEventLoopRuns() {
    std::atomic<bool> fired{false};
    ProcessWatchdog::Options options;
    options.timeoutMs = 500;
    options.heartbeatMs = 50;
    options.onTimeout = [&fired]() { fired.store(true); };

    ProcessWatchdog watchdog(options);
    watchdog.start();

    // The event loop keeps running, so the heartbeat timer keeps reporting.
    QEventLoop loop;
    QTimer::singleShot(1500, &loop, [&loop]() { loop.quit(); });
    loop.exec();
    watchdog.stop();

    assert(!fired.load());
    assert(!watchdog.fired());
}

// A watchdog without a timeout does nothing at all.
void testWatchdogCanBeDisabled() {
    std::atomic<bool> fired{false};
    ProcessWatchdog::Options options;
    options.timeoutMs = 0;
    options.onTimeout = [&fired]() { fired.store(true); };

    ProcessWatchdog watchdog(options);
    watchdog.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    watchdog.stop();

    assert(!fired.load());
}

} // namespace

void runProcessWatchdogTests() {
    testWatchdogFiresWhenTheEventLoopIsStuck();
    testWatchdogStaysQuietWhileTheEventLoopRuns();
    testWatchdogCanBeDisabled();
}

} // namespace sc::tests
