#include <QApplication>
#include <QCoreApplication>
#include <QFileInfo>
#include <QScopedPointer>
#include <QTimer>

#include <cstdio>

#include "clioptions.h"
#include "toolog.h"
#include "transferclient.h"
#include "transferserver.h"
#include "ui/statuswindow.h"

namespace {

/** 解析命令行之前先扫描 --ui/--gui，以决定创建 QApplication 还是 QCoreApplication */
bool wantsUi(int argc, char *argv[])
{
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == QLatin1String("--ui") || arg == QLatin1String("--gui"))
            return true;
    }
    return false;
}

} // namespace

int main(int argc, char *argv[])
{
    // 两种启动模式：--ui/--gui 弹出状态窗口（QApplication）；缺省纯命令行（QCoreApplication）
    QScopedPointer<QCoreApplication> app;
    if (wantsUi(argc, argv))
        app.reset(new QApplication(argc, argv));
    else
        app.reset(new QCoreApplication(argc, argv));

    QCoreApplication::setApplicationName(QStringLiteral("FileTransferTool"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));

    Tools::setupConsole();

    const CliResult cli = parseCliOptions(app->arguments());
    switch (cli.status) {
    case CliStatus::Help:
        fprintf(stdout, "%s\n", cli.helpText.toUtf8().constData());
        return 0;
    case CliStatus::Version:
        fprintf(stdout, "%s %s\n", qPrintable(QCoreApplication::applicationName()),
                qPrintable(QCoreApplication::applicationVersion()));
        return 0;
    case CliStatus::Error:
        Tools::error(cli.error);
        fprintf(stderr, "\n%s\n", cli.helpText.toUtf8().constData());
        return 1;
    case CliStatus::Ok:
        break;
    }

    const CliOptions options = cli.options;

    TransferServer server(options);
    QString listenError;
    if (options.listenEnabled && !server.start(&listenError)) {
        Tools::error(QStringLiteral("监听启动失败（端口 %1）：%2")
                         .arg(options.listenPort)
                         .arg(listenError));
        return 1;
    }

    QString listenLine;
    if (options.listenEnabled) {
        listenLine = QStringLiteral("监听已启动：%1:%2（文件根目录 %3）")
                         .arg(options.listenAddress)
                         .arg(server.listeningPort())
                         .arg(options.storeDir);
    } else {
        listenLine = QStringLiteral("监听未启用（--listen-port 0），仅作主动发起方");
    }
    Tools::info(listenLine);

    // UI 模式：状态窗口订阅服务端信号；控制台日志两种模式下均完整输出
    StatusWindow *window = nullptr;
    if (options.ui) {
        window = new StatusWindow;
        window->setListenInfo(listenLine);
        QObject::connect(&server, &TransferServer::sessionProgress, window,
                         &StatusWindow::showProgress);
        QObject::connect(&server, &TransferServer::fileCompleted, window,
                         &StatusWindow::showFileDone);
        QObject::connect(&server, &TransferServer::sessionEvent, window,
                         &StatusWindow::appendLog);
        window->show();
    }

    if (options.op == CliOptions::Op::None) {
        if (!options.listenEnabled) {
            Tools::error(QStringLiteral("既未启用监听也未指定 --op，没有可执行的任务"));
            return 1;
        }
        Tools::info(window ? QStringLiteral("仅监听模式，关闭窗口退出")
                           : QStringLiteral("仅监听模式，按 Ctrl+C 退出"));
        return app->exec();
    }

    TransferClient client(options);
    int exitCode = 0;
    QObject::connect(&client, &TransferClient::finished, app.data(),
                     [&app, &exitCode, window](int code, const QString &summary) {
                         exitCode = code;
                         if (window) {
                             window->appendLog(
                                 QStringLiteral("任务结束（退出码 %1）：%2").arg(code).arg(summary));
                         } else {
                             app->exit(code);
                         }
                     });
    if (window) {
        const QString taskName = options.op == CliOptions::Op::Send
                                     ? QFileInfo(options.sourcePath).fileName()
                                     : QFileInfo(options.remotePath).fileName();
        QObject::connect(&client, &TransferClient::progress, window,
                         [window, taskName](qint64 transferred, qint64 total, double) {
                             window->showProgress(taskName, transferred, total);
                         });
    }
    QTimer::singleShot(0, &client, &TransferClient::start);

    const int execCode = app->exec();
    server.stop();
    return window ? exitCode : execCode;
}
