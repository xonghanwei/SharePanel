#include "clioptions.h"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDir>
#include <QFileInfo>

namespace {

bool parsePort(const QString &text, quint16 *port)
{
    bool ok = false;
    const int value = text.toInt(&ok);
    if (!ok || value < 0 || value > 65535)
        return false;
    *port = static_cast<quint16>(value);
    return true;
}

} // namespace

CliResult parseCliOptions(const QStringList &arguments)
{
    CliResult result;

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("文件传输工具：同一实例既可监听接收，也可主动 send/pull；"
                       "缺省纯命令行模式，--ui 弹出传输状态窗口"));

    parser.addHelpOption();
    parser.addVersionOption();

    const QCommandLineOption listenPortOpt(
        QStringLiteral("listen-port"),
        QStringLiteral("本实例监听端口（0 表示不监听）"), QStringLiteral("port"),
        QStringLiteral("9600"));
    const QCommandLineOption listenAddressOpt(
        QStringLiteral("listen-address"), QStringLiteral("监听绑定地址"),
        QStringLiteral("address"), QStringLiteral("0.0.0.0"));
    const QCommandLineOption opOpt(
        QStringLiteral("op"),
        QStringLiteral("操作类型：send（推送）或 pull（拉取）；缺省仅监听"),
        QStringLiteral("mode"));
    const QCommandLineOption hostOpt(QStringLiteral("host"), QStringLiteral("目标终端地址（IP 或主机名）"),
                                     QStringLiteral("host"));
    const QCommandLineOption portOpt(QStringLiteral("port"), QStringLiteral("目标终端监听端口"),
                                     QStringLiteral("port"), QStringLiteral("9600"));
    const QCommandLineOption sourceOpt(QStringLiteral("source"), QStringLiteral("send：本地源文件路径"),
                                       QStringLiteral("path"));
    const QCommandLineOption remoteOpt(QStringLiteral("remote"),
                                       QStringLiteral("pull：目标终端上的文件路径（相对其 store-dir）"),
                                       QStringLiteral("path"));
    const QCommandLineOption destOpt(
        QStringLiteral("dest"),
        QStringLiteral("send：远端保存相对路径（默认取源文件名）；pull：本地保存路径"),
        QStringLiteral("path"));
    const QCommandLineOption storeDirOpt(
        QStringLiteral("store-dir"), QStringLiteral("本实例对外/接收文件的根目录"),
        QStringLiteral("dir"), QDir::currentPath());
    const QCommandLineOption noResumeOpt(QStringLiteral("no-resume"),
                                         QStringLiteral("禁用断点续传（忽略已存在的 .part）"));
    const QCommandLineOption overwriteOpt(QStringLiteral("overwrite"),
                                          QStringLiteral("允许覆盖已存在的目标文件"));
    const QCommandLineOption anyPathOpt(
        QStringLiteral("allow-any-path"),
        QStringLiteral("允许远端使用绝对路径（默认仅限 store-dir 内的相对路径）"));
    const QCommandLineOption timeoutOpt(QStringLiteral("timeout"),
                                        QStringLiteral("连接/空闲超时（秒）"), QStringLiteral("sec"),
                                        QStringLiteral("30"));
    const QCommandLineOption chunkOpt(QStringLiteral("chunk"),
                                      QStringLiteral("数据帧负载大小（字节，1KiB~4MiB）"),
                                      QStringLiteral("bytes"), QStringLiteral("65536"));
    const QCommandLineOption verboseOpt(QStringLiteral("verbose"),
                                       QStringLiteral("输出协议级调试日志"));
    const QCommandLineOption uiOpt(
        QStringList{QStringLiteral("ui"), QStringLiteral("gui")},
        QStringLiteral("带 UI 窗口启动：弹出传输状态/进度/结果窗口；缺省为纯命令行模式"));

    parser.addOptions({listenPortOpt, listenAddressOpt, opOpt, hostOpt, portOpt, sourceOpt,
                       remoteOpt, destOpt, storeDirOpt, noResumeOpt, overwriteOpt, anyPathOpt,
                       timeoutOpt, chunkOpt, verboseOpt, uiOpt});

    if (!parser.parse(arguments)) {
        result.status = CliStatus::Error;
        result.error = parser.errorText();
        result.helpText = parser.helpText();
        return result;
    }
    if (parser.isSet(QStringLiteral("help"))) {
        result.status = CliStatus::Help;
        result.helpText = parser.helpText();
        return result;
    }
    if (parser.isSet(QStringLiteral("version"))) {
        result.status = CliStatus::Version;
        return result;
    }

    CliOptions &opts = result.options;

    if (!parsePort(parser.value(listenPortOpt), &opts.listenPort)) {
        result.status = CliStatus::Error;
        result.error = QStringLiteral("--listen-port 取值非法：%1").arg(parser.value(listenPortOpt));
        result.helpText = parser.helpText();
        return result;
    }
    opts.listenEnabled = opts.listenPort != 0;
    opts.listenAddress = parser.value(listenAddressOpt).trimmed();

    const QString opText = parser.value(opOpt).trimmed().toLower();
    if (opText.isEmpty() || opText == QLatin1String("none")) {
        opts.op = CliOptions::Op::None;
    } else if (opText == QLatin1String("send")) {
        opts.op = CliOptions::Op::Send;
    } else if (opText == QLatin1String("pull")) {
        opts.op = CliOptions::Op::Pull;
    } else {
        result.status = CliStatus::Error;
        result.error = QStringLiteral("--op 取值非法：%1（应为 send 或 pull）").arg(opText);
        result.helpText = parser.helpText();
        return result;
    }

    opts.host = parser.value(hostOpt).trimmed();
    if (!parsePort(parser.value(portOpt), &opts.targetPort) || opts.targetPort == 0) {
        result.status = CliStatus::Error;
        result.error = QStringLiteral("--port 取值非法：%1").arg(parser.value(portOpt));
        result.helpText = parser.helpText();
        return result;
    }
    opts.sourcePath = parser.value(sourceOpt).trimmed();
    opts.remotePath = parser.value(remoteOpt).trimmed();
    opts.destPath = parser.value(destOpt).trimmed();

    opts.storeDir = QFileInfo(parser.value(storeDirOpt)).absoluteFilePath();
    opts.resume = !parser.isSet(noResumeOpt);
    opts.overwrite = parser.isSet(overwriteOpt);
    opts.allowAnyPath = parser.isSet(anyPathOpt);
    opts.verbose = parser.isSet(verboseOpt);
    opts.ui = parser.isSet(uiOpt);

    bool ok = false;
    const int timeout = parser.value(timeoutOpt).toInt(&ok);
    if (!ok || timeout < 1 || timeout > 3600) {
        result.status = CliStatus::Error;
        result.error = QStringLiteral("--timeout 取值非法：%1").arg(parser.value(timeoutOpt));
        result.helpText = parser.helpText();
        return result;
    }
    opts.timeoutSecs = timeout;

    const int chunk = parser.value(chunkOpt).toInt(&ok);
    if (!ok || chunk < 1024 || chunk > 4 * 1024 * 1024) {
        result.status = CliStatus::Error;
        result.error =
            QStringLiteral("--chunk 取值非法：%1（范围 1024~4194304）").arg(parser.value(chunkOpt));
        result.helpText = parser.helpText();
        return result;
    }
    opts.chunkSize = chunk;

    if (opts.op == CliOptions::Op::Send) {
        if (opts.host.isEmpty() || opts.sourcePath.isEmpty()) {
            result.status = CliStatus::Error;
            result.error = QStringLiteral("send 模式必须提供 --host 与 --source");
            result.helpText = parser.helpText();
            return result;
        }
        opts.sourcePath = QFileInfo(opts.sourcePath).absoluteFilePath();
    } else if (opts.op == CliOptions::Op::Pull) {
        if (opts.host.isEmpty() || opts.remotePath.isEmpty()) {
            result.status = CliStatus::Error;
            result.error = QStringLiteral("pull 模式必须提供 --host 与 --remote");
            result.helpText = parser.helpText();
            return result;
        }
    }

    result.status = CliStatus::Ok;
    return result;
}
