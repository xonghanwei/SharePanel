#pragma once

#include <atomic>
#include <QObject>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <thread>

namespace sc {

// Watches the event loop of the process from a thread that never takes a lock
// of the application.
//
// A group server that gets stuck in its event loop keeps its pid and its
// listening socket: the exit code of the process never reports the failure.
// The clients see a connection that is established but that never answers,
// and the upper server keeps dispatching to it.
//
// This watchdog notices that the event loop stopped making progress, writes
// what it can about the state of the threads and ends the process, so that
// the supervisor or the service manager can start a fresh one.
//
// The watchdog thread only reads an atomic counter and writes into the
// diagnosis file; it never takes a lock of the application. That is what
// keeps it alive when the application itself is stuck.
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
        // Called instead of ending the process. The tests use it to observe
        // the watchdog; an application leaves it empty.
        std::function<void()> onTimeout;
    };

    explicit ProcessWatchdog(Options options, QObject* parent = nullptr);
    ~ProcessWatchdog() override;

    // Starts the watchdog thread. The heartbeat timer is installed on the
    // event loop of the thread this object lives in, so a blocked event loop
    // stops reporting.
    void start();

    // Stops the watchdog thread.
    void stop();

    // True when the watchdog ended the process.
    bool fired() const { return fired_.load(); }

    // Reports that the event loop is alive. The watchdog installs a timer
    // that does this on its own; an application may call it as well.
    void heartbeat();

    // Writes the diagnosis of the current process into the given file.
    static void writeDiagnosis(const QString& path, const QString& reason);

private:
    void watchLoop();
    static qint64 nowMs();
    static QString describeThreads();

    Options options_;
    std::atomic<qint64> lastHeartbeat_{0};
    std::atomic<bool> fired_{false};
    std::atomic<bool> stopping_{false};
    std::thread thread_;
    QTimer heartbeatTimer_;
};

} // namespace sc
