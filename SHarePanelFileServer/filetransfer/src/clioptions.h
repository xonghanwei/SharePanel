#pragma once

#include <QString>
#include <QStringList>

/** 命令行参数模型（解析与校验后与业务层共享） */
struct CliOptions {
    enum class Op { None, Send, Pull };

    quint16 listenPort = 9600;
    QString listenAddress = QStringLiteral("0.0.0.0");
    bool listenEnabled = true;

    Op op = Op::None;
    QString host;
    quint16 targetPort = 9600;
    QString sourcePath;   // send：本地源文件（绝对路径）
    QString remotePath;   // pull：远端相对路径
    QString destPath;     // send：远端保存相对路径；pull：本地保存路径
    QString storeDir;     // 本实例对外/接收文件根目录（绝对路径）

    bool resume = true;
    bool overwrite = false;
    bool allowAnyPath = false;
    int timeoutSecs = 30;
    int chunkSize = 65536;
    bool verbose = false;
    bool ui = false; // --ui/--gui：弹出状态窗口；缺省为纯命令行模式
};

enum class CliStatus { Ok, Help, Version, Error };

struct CliResult {
    CliStatus status = CliStatus::Ok;
    CliOptions options;
    QString error;
    QString helpText;
};

/** 解析命令行；不依赖 QApplication，可在 main 中直接使用 */
CliResult parseCliOptions(const QStringList &arguments);
