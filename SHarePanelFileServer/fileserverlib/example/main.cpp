// FileServerLib 最小示例：把文件服务器嵌进自己的进程。
// 用法：FileServerLibDemo <store-dir> [运行秒数=30] [协议端口=9600] [网页端口=9601]
// 运行后浏览器打开 http://127.0.0.1:9601/ 即可上传下载。

#include "fileserver.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QTimer>

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    const QString storeDir = argc > 1 ? QString::fromLocal8Bit(argv[1])
                                      : QStringLiteral("demo-share");
    const int runSeconds = argc > 2 ? QString::fromLocal8Bit(argv[2]).toInt() : 30;
    const int listenPort = argc > 3 ? QString::fromLocal8Bit(argv[3]).toInt() : 9600;
    const int httpPort = argc > 4 ? QString::fromLocal8Bit(argv[4]).toInt() : 9601;

    // 把库日志接到 qDebug，宿主可换成自己的日志系统。
    FileServer::installLogHandler([](int level, const QString &scope, const QString &text) {
        qInfo().noquote() << QStringLiteral("[%1] %2 %3").arg(level).arg(scope, text);
    });

    FileServer server;
    FileServer::Options options;
    options.storeDir = storeDir;
    options.listenPort = listenPort;
    options.httpPort = httpPort;
    options.maxThreads = 8;

    QString error;
    if (!server.start(options, &error)) {
        qCritical().noquote() << QStringLiteral("启动失败：") << error;
        return 1;
    }
    qInfo().noquote() << QStringLiteral("协议：") << server.protocolAddress()
                      << QStringLiteral(" 网页：") << server.webUrl();

    QTimer statsTimer;
    QObject::connect(&statsTimer, &QTimer::timeout, &server, [&server]() {
        const FileServer::Stats stats = server.stats();
        qInfo().noquote() << QStringLiteral("统计：ok=%1 failed=%2 skipped=%3 bytes=%4 活跃=%5")
                                 .arg(stats.ok).arg(stats.failed).arg(stats.skipped)
                                 .arg(stats.bytes).arg(stats.activeInbound);
    });
    statsTimer.start(5000);

    if (runSeconds > 0) {
        qInfo().noquote() << QStringLiteral("%1 秒后自动退出").arg(runSeconds);
        QTimer::singleShot(runSeconds * 1000, &app, &QCoreApplication::quit);
    }

    const int code = app.exec();
    server.stop();
    qInfo().noquote() << QStringLiteral("已停止（%1）")
                             .arg(QDateTime::currentDateTime().toString("HH:mm:ss"));
    return code;
}
