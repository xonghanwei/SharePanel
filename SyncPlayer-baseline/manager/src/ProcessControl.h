#pragma once

#include <QString>

namespace syncplayer::manager {

struct ProcessStatus {
    bool running = false;
    qint64 pid = 0;
};

// 跨平台进程控制：Windows/Linux 支持查询、启动与停止；Android 只支持启动本应用内组件。
class ProcessControl {
public:
    static ProcessStatus query(const QString& exePath, const QString& processName);
    static bool start(const QString& exePath, const QString& arguments, const QString& workDir,
                      QString* error);
    static bool stop(const QString& exePath, const QString& processName, QString* error);
    static QString fileVersion(const QString& exePath);
    static QString sha256(const QString& filePath);
};

} // namespace syncplayer::manager
