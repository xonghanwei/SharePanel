#pragma once

#include "SharePanel/Runtime/ProcessWatchdog.h"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QProcessEnvironment>
#include <QSet>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>

namespace sc {
namespace detail {

// Qt 6.4 does not expose QCommandLineParser::options(); track the options
// registered by the helper so it is safe to call once per application.
inline QSet<QString>& registeredWatchdogOptions() {
    static QSet<QString> registered;
    return registered;
}

inline bool hasCliOption(const QString& name) {
    return registeredWatchdogOptions().contains(name);
}

inline int envInt(const QString& key, int fallback) {
    const QString raw =
        QProcessEnvironment::systemEnvironment().value(key).trimmed();
    if (raw.isEmpty()) {
        return fallback;
    }
    bool ok = false;
    const int value = raw.toInt(&ok);
    return ok && value >= 0 ? value : fallback;
}

inline QString envString(const QString& key, const QString& fallback) {
    const QString raw =
        QProcessEnvironment::systemEnvironment().value(key).trimmed();
    return raw.isEmpty() ? fallback : raw;
}

} // namespace detail

// Registers the common software-watchdog CLI options. Safe to call even when
// the application already declared some of them with extra defaults.
inline void addSoftwareWatchdogOptions(QCommandLineParser& parser) {
    auto addOnce = [&parser](const QString& name, const QString& description,
                             const QString& valueName, const QString& defaultValue) {
        if (detail::hasCliOption(name)) {
            return;
        }
        detail::registeredWatchdogOptions().insert(name);
        QCommandLineOption option(name, description, valueName);
        if (!defaultValue.isNull()) {
            option.setDefaultValue(defaultValue);
        }
        parser.addOption(option);
    };
    addOnce(QStringLiteral("watchdog-timeout-ms"),
            QStringLiteral("Software watchdog timeout in ms (0 disables; default 30000)"),
            QStringLiteral("ms"),
            QString::number(detail::envInt(
                QStringLiteral("SHAREPANEL_WATCHDOG_TIMEOUT_MS"), 30000)));
    addOnce(QStringLiteral("watchdog-heartbeat-ms"),
            QStringLiteral("Software watchdog heartbeat interval in ms (default 1000)"),
            QStringLiteral("ms"),
            QString::number(detail::envInt(
                QStringLiteral("SHAREPANEL_WATCHDOG_HEARTBEAT_MS"), 1000)));
    addOnce(QStringLiteral("watchdog-dump"),
            QStringLiteral("Software watchdog diagnosis file (default stderr)"),
            QStringLiteral("path"),
            detail::envString(QStringLiteral("SHAREPANEL_WATCHDOG_DUMP"), QString()));
    addOnce(QStringLiteral("watchdog-self-test-ms"),
            QStringLiteral("Block the event loop for this many ms to verify the watchdog; "
                           "the process is expected to exit 70"),
            QStringLiteral("ms"),
            QString::number(detail::envInt(
                QStringLiteral("SHAREPANEL_WATCHDOG_SELF_TEST_MS"), 0)));
}

// Creates and starts the software watchdog for the main event loop.
// The returned guard must outlive app.exec(); timeoutMs=0 disables it.
inline std::unique_ptr<ProcessWatchdog> startSoftwareWatchdog(
    QCommandLineParser& parser, const QString& serverName, QObject* parent = nullptr) {
    auto readInt = [&parser](const QString& name, const QString& env, int fallback) -> int {
        if (parser.isSet(name)) {
            bool ok = false;
            const int value = parser.value(name).toInt(&ok);
            if (ok && value >= 0) {
                return value;
            }
        }
        return detail::envInt(env, fallback);
    };
    ProcessWatchdog::Options options;
    options.timeoutMs = readInt(QStringLiteral("watchdog-timeout-ms"),
                                QStringLiteral("SHAREPANEL_WATCHDOG_TIMEOUT_MS"), 30000);
    options.heartbeatMs = std::max(100, readInt(QStringLiteral("watchdog-heartbeat-ms"),
                                                QStringLiteral("SHAREPANEL_WATCHDOG_HEARTBEAT_MS"),
                                                1000));
    options.dumpPath = parser.isSet(QStringLiteral("watchdog-dump"))
        ? parser.value(QStringLiteral("watchdog-dump"))
        : detail::envString(QStringLiteral("SHAREPANEL_WATCHDOG_DUMP"), QString());
    options.serverName = serverName;
    options.object = detail::envString(QStringLiteral("SHAREPANEL_SUPERVISOR_PROCESS"), QString());

    auto watchdog = std::make_unique<ProcessWatchdog>(options, parent);
    if (options.timeoutMs > 0) {
        watchdog->start();
        std::printf("[watchdog] enabled server=%s timeoutMs=%d heartbeatMs=%d\n",
                    serverName.toUtf8().constData(), options.timeoutMs,
                    options.heartbeatMs);
        std::fflush(stdout);
    } else {
        std::printf("[watchdog] disabled server=%s\n", serverName.toUtf8().constData());
        std::fflush(stdout);
    }
    // Applications that already implement --watchdog-self-test-ms handle it
    // themselves; the rest get the same capability here.
    if (options.timeoutMs > 0) {
        const int selfTestMs = readInt(QStringLiteral("watchdog-self-test-ms"),
                                       QStringLiteral("SHAREPANEL_WATCHDOG_SELF_TEST_MS"), 0);
        if (selfTestMs > 0) {
            QTimer::singleShot(300, parent, [selfTestMs]() {
                std::printf("[watchdog] self test: blocking event loop for %d ms\n",
                            selfTestMs);
                std::fflush(stdout);
                std::this_thread::sleep_for(std::chrono::milliseconds(selfTestMs));
            });
        }
    }
    return watchdog;
}

// Variant for applications with a custom CLI parser: configured entirely
// through SHAREPANEL_WATCHDOG_TIMEOUT_MS / _HEARTBEAT_MS / _DUMP.
inline std::unique_ptr<ProcessWatchdog> startSoftwareWatchdogFromEnv(
    const QString& serverName, QObject* parent = nullptr) {
    ProcessWatchdog::Options options;
    options.timeoutMs = detail::envInt(
        QStringLiteral("SHAREPANEL_WATCHDOG_TIMEOUT_MS"), 30000);
    options.heartbeatMs = std::max(100, detail::envInt(
        QStringLiteral("SHAREPANEL_WATCHDOG_HEARTBEAT_MS"), 1000));
    options.dumpPath = detail::envString(
        QStringLiteral("SHAREPANEL_WATCHDOG_DUMP"), QString());
    options.serverName = serverName;
    options.object = detail::envString(
        QStringLiteral("SHAREPANEL_SUPERVISOR_PROCESS"), QString());

    auto watchdog = std::make_unique<ProcessWatchdog>(options, parent);
    if (options.timeoutMs > 0) {
        watchdog->start();
        std::printf("[watchdog] enabled server=%s timeoutMs=%d heartbeatMs=%d\n",
                    serverName.toUtf8().constData(), options.timeoutMs,
                    options.heartbeatMs);
        std::fflush(stdout);
    } else {
        std::printf("[watchdog] disabled server=%s\n", serverName.toUtf8().constData());
        std::fflush(stdout);
    }
    return watchdog;
}

} // namespace sc
