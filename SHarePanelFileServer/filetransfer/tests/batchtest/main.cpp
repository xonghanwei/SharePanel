#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>

#include <cstdio>
#include <functional>

#include "batchtransfer.h"
#include "clioptions.h"
#include "fileservice.h"
#include "toolog.h"
#include "transferclient.h"
#include "transferserver.h"

namespace {

int g_pass = 0;
int g_fail = 0;
QStringList g_failures;

void check(bool ok, const QString &label)
{
    if (ok) {
        ++g_pass;
        fprintf(stdout, "[PASS] %s\n", qPrintable(label));
    } else {
        ++g_fail;
        g_failures << label;
        fprintf(stdout, "[FAIL] %s\n", qPrintable(label));
    }
    fflush(stdout);
}

void note(const QString &text)
{
    fprintf(stdout, "[INFO] %s\n", qPrintable(text));
    fflush(stdout);
}

bool waitFor(const std::function<bool()> &predicate, int timeoutMs)
{
    if (predicate())
        return true;

    QEventLoop loop;
    QTimer poll;
    poll.setInterval(10);
    QObject::connect(&poll, &QTimer::timeout, &loop, [&predicate, &loop]() {
        if (predicate())
            loop.quit();
    });
    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
    poll.start();
    guard.start(timeoutMs);
    loop.exec();
    poll.stop();
    return predicate();
}

void settle(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

bool writeRandomFile(const QString &path, qint64 size, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (error)
            *error = file.errorString();
        return false;
    }
    QByteArray block(64 * 1024, Qt::Uninitialized);
    qint64 remaining = size;
    while (remaining > 0) {
        const int take = static_cast<int>(qMin<qint64>(remaining, block.size()));
        if (take >= 4) {
            QRandomGenerator *gen = QRandomGenerator::global();
            gen->fillRange(reinterpret_cast<quint32 *>(block.data()),
                           static_cast<qsizetype>(take / 4));
        }
        if (file.write(block.constData(), take) != take) {
            if (error)
                *error = file.errorString();
            return false;
        }
        remaining -= take;
    }
    file.close();
    return true;
}

bool writeTextFile(const QString &path, qint64 size, const QString &linePrefix, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        if (error)
            *error = file.errorString();
        return false;
    }
    qint64 written = 0;
    int line = 0;
    while (written < size) {
        const QByteArray data = QStringLiteral("%1,%2,批量传输测试数据\n")
                                    .arg(linePrefix)
                                    .arg(++line)
                                    .toUtf8();
        const int take = static_cast<int>(qMin<qint64>(data.size(), size - written));
        if (file.write(data.constData(), take) != take) {
            if (error)
                *error = file.errorString();
            return false;
        }
        written += take;
    }
    file.close();
    return true;
}

QString sha256Of(const QString &path)
{
    QString hash;
    FileService::computeSha256(path, &hash, nullptr);
    return hash;
}

bool fileMatches(const QString &sourcePath, const QString &targetPath)
{
    const QFileInfo source(sourcePath);
    const QFileInfo target(targetPath);
    if (!target.exists() || !target.isFile())
        return false;
    if (source.size() != target.size())
        return false;
    return sha256Of(sourcePath) == sha256Of(targetPath);
}

struct BatchWatcher {
    int finished = 0;
    int completed = -1;
    int failed = -1;
    int cancelled = -1;

    void attach(BatchTransferManager *manager)
    {
        QObject::connect(manager, &BatchTransferManager::batchFinished, manager,
                         [this](int c, int f, int x) {
                             ++finished;
                             completed = c;
                             failed = f;
                             cancelled = x;
                         });
    }
};

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    Tools::setupConsole();

    QTemporaryDir tempDir;
    if (!tempDir.isValid()) {
        fprintf(stderr, "无法创建临时目录\n");
        return 1;
    }
    tempDir.setAutoRemove(true);

    const QString sourceDir = QDir(tempDir.path()).absoluteFilePath(QStringLiteral("source"));
    const QString storeDir = QDir(tempDir.path()).absoluteFilePath(QStringLiteral("store"));
    const QString pullDir = QDir(tempDir.path()).absoluteFilePath(QStringLiteral("pull"));
    QDir().mkpath(sourceDir);
    QDir().mkpath(storeDir);
    QDir().mkpath(pullDir);

    note(QStringLiteral("临时目录：%1").arg(tempDir.path()));

    // 准备混合格式/大小的文件
    struct SourceFile {
        QString name;
        qint64 size;
        QString kind; // "empty" / "random" / "text"
    };
    const QList<SourceFile> sourceFiles = {
        {QStringLiteral("empty_0b.bin"), 0, QStringLiteral("empty")},
        {QStringLiteral("note_1kb.txt"), 1024, QStringLiteral("text")},
        {QStringLiteral("table_100kb.csv"), 100 * 1024, QStringLiteral("text")},
        {QStringLiteral("blob_2mb.bin"), 2 * 1024 * 1024, QStringLiteral("random")},
        {QStringLiteral("photo_5mb.jpg"), 5 * 1024 * 1024, QStringLiteral("random")},
        {QStringLiteral("中文文件名.txt"), 1024, QStringLiteral("text")},
    };

    bool prepared = true;
    for (const SourceFile &file : sourceFiles) {
        const QString path = QDir(sourceDir).absoluteFilePath(file.name);
        QString error;
        bool ok = true;
        if (file.kind == QLatin1String("random")) {
            ok = writeRandomFile(path, file.size, &error);
        } else if (file.kind == QLatin1String("text")) {
            ok = writeTextFile(path, file.size, file.name, &error);
        } else {
            QFile empty(path);
            ok = empty.open(QIODevice::WriteOnly | QIODevice::Truncate);
            empty.close();
            if (!ok)
                error = empty.errorString();
        }
        if (!ok) {
            fprintf(stderr, "准备文件失败：%s（%s）\n", qPrintable(path), qPrintable(error));
            prepared = false;
        }
    }
    check(prepared, QStringLiteral("用例准备：混合格式/大小源文件创建完成"));

    // 启动内嵌接收端（端口 0 由系统分配）
    CliOptions serverOptions;
    serverOptions.listenAddress = QStringLiteral("127.0.0.1");
    serverOptions.listenPort = 0;
    serverOptions.storeDir = storeDir;
    serverOptions.resume = true;
    serverOptions.overwrite = false;
    serverOptions.timeoutSecs = 60;
    serverOptions.chunkSize = 256; // 放慢 pull 下发，便于观察进度/取消

    TransferServer server(serverOptions);
    QString serverError;
    const bool serverStarted = server.start(&serverError);
    check(serverStarted, QStringLiteral("内嵌接收端启动（端口 0 自动分配）%1")
                             .arg(serverStarted ? QString() : serverError));
    const quint16 port = server.listeningPort();
    note(QStringLiteral("接收端监听端口：%1").arg(static_cast<int>(port)));
    if (!serverStarted || port == 0) {
        fprintf(stderr, "接收端不可用，测试终止\n");
        return 1;
    }

    // ============ 用例 A：并发=2 批量 send ============
    {
        note(QStringLiteral("===== 用例 A：并发=2 批量 send 全部文件 ====="));
        BatchTransferManager manager;
        BatchConfig config;
        config.host = QStringLiteral("127.0.0.1");
        config.port = port;
        config.maxConcurrent = 2;
        config.overwrite = false;
        config.resume = true;
        config.timeoutSecs = 60;
        config.chunkSize = 65536;
        manager.setConfig(config);

        BatchWatcher watcher;
        watcher.attach(&manager);

        QStringList ids;
        for (const SourceFile &file : sourceFiles)
            ids << manager.enqueueSend(QDir(sourceDir).absoluteFilePath(file.name), file.name);

        manager.start();
        const bool finished = waitFor([&watcher]() { return watcher.finished > 0; }, 60000);
        check(finished, QStringLiteral("A：批量完成回调在 60 秒内触发"));
        settle(300);
        check(watcher.finished == 1, QStringLiteral("A：batchFinished 恰好一次（实际 %1）")
                                         .arg(watcher.finished));
        check(watcher.completed == sourceFiles.size(),
              QStringLiteral("A：全部任务 Completed（完成 %1 / 期望 %2）")
                  .arg(watcher.completed)
                  .arg(sourceFiles.size()));

        const QList<BatchTask> tasks = manager.tasks();
        int completedTasks = 0;
        for (const BatchTask &task : tasks) {
            if (task.status == BatchTaskStatus::Completed)
                ++completedTasks;
        }
        check(completedTasks == sourceFiles.size(), QStringLiteral("A：任务状态均为 Completed"));

        bool allMatch = true;
        for (const SourceFile &file : sourceFiles) {
            const QString sourcePath = QDir(sourceDir).absoluteFilePath(file.name);
            const QString targetPath = QDir(storeDir).absoluteFilePath(file.name);
            const bool match = fileMatches(sourcePath, targetPath);
            if (!match) {
                allMatch = false;
                note(QStringLiteral("A：不一致 %1 → %2（%3 字节）")
                         .arg(file.name, targetPath)
                         .arg(file.size));
            }
        }
        check(allMatch, QStringLiteral("A：目标文件存在且大小与 SHA-256 全部一致"));
    }

    // ============ 用例 B：8MB 暂停 / 继续（续传） ============
    {
        note(QStringLiteral("===== 用例 B：8MB 文件暂停后继续（验证续传） ====="));
        const QString bigName = QStringLiteral("resume_8mb.bin");
        const QString bigSource = QDir(sourceDir).absoluteFilePath(bigName);
        const qint64 bigSize = 8 * 1024 * 1024;
        QString error;
        check(writeRandomFile(bigSource, bigSize, &error), QStringLiteral("B：生成 8MB 随机文件"));

        BatchTransferManager manager;
        BatchConfig config;
        config.host = QStringLiteral("127.0.0.1");
        config.port = port;
        config.maxConcurrent = 1;
        config.overwrite = false;
        config.resume = true;
        config.timeoutSecs = 60;
        config.chunkSize = 64; // 降低帧大小，使 8MB 传输持续时间足以观察 15% 进度
        manager.setConfig(config);

        BatchWatcher watcher;
        watcher.attach(&manager);

        const QString id = manager.enqueueSend(bigSource, bigName);
        manager.start();

        const qint64 threshold = bigSize * 15 / 100;
        const bool reached15 = waitFor(
            [&manager, id, threshold]() {
                const BatchTask task = manager.task(id);
                return task.transferred >= threshold
                       || task.status == BatchTaskStatus::Completed
                       || task.status == BatchTaskStatus::Failed;
            },
            15000);
        const BatchTask beforePause = manager.task(id);
        check(reached15, QStringLiteral("B：观察到进度超过 15%（已传 %1 字节）")
                             .arg(beforePause.transferred));
        check(beforePause.status == BatchTaskStatus::Running,
              QStringLiteral("B：暂停前任务处于传输中"));

        manager.pauseAll();
        const BatchTask pausedTask = manager.task(id);
        check(pausedTask.status == BatchTaskStatus::Paused,
              QStringLiteral("B：pauseAll 后任务变为 Paused"));
        check(pausedTask.transferred > 0,
              QStringLiteral("B：暂停保留了已传字节（%1）").arg(pausedTask.transferred));
        settle(300);
        check(manager.task(id).status == BatchTaskStatus::Paused,
              QStringLiteral("B：中止后的 finished(7) 未被计入失败"));
        check(watcher.finished == 0, QStringLiteral("B：暂停时批量未结束"));

        manager.resumeAll();
        const bool finished = waitFor([&watcher]() { return watcher.finished > 0; }, 60000);
        check(finished, QStringLiteral("B：继续后批量完成（60 秒内）"));
        settle(300);
        check(watcher.finished == 1, QStringLiteral("B：batchFinished 恰好一次"));
        check(watcher.completed == 1, QStringLiteral("B：任务为 Completed（完成 %1）")
                                          .arg(watcher.completed));
        check(manager.task(id).status == BatchTaskStatus::Completed,
              QStringLiteral("B：任务状态 Completed"));

        const QString target = QDir(storeDir).absoluteFilePath(bigName);
        check(fileMatches(bigSource, target), QStringLiteral("B：续传完成后 SHA-256 一致"));
    }

    // ============ 用例 C：pull 哈希一致 + 取消删除 .part ============
    {
        note(QStringLiteral("===== 用例 C：pull 两个文件 + 取消大任务 ====="));
        const QString pullRemote1 = QStringLiteral("pull_small.bin");
        const QString pullRemote2 = QStringLiteral("中文拉取.txt");
        QString error;
        check(writeRandomFile(QDir(storeDir).absoluteFilePath(pullRemote1), 1024 * 1024, &error),
              QStringLiteral("C：准备远端 1MB 文件"));
        check(writeTextFile(QDir(storeDir).absoluteFilePath(pullRemote2), 300 * 1024,
                            QStringLiteral("中文"), &error),
              QStringLiteral("C：准备远端 300KB 中文文件"));

        BatchTransferManager manager;
        BatchConfig config;
        config.host = QStringLiteral("127.0.0.1");
        config.port = port;
        config.maxConcurrent = 1;
        config.overwrite = false;
        config.resume = true;
        config.timeoutSecs = 60;
        config.chunkSize = 65536;
        manager.setConfig(config);

        BatchWatcher watcher;
        watcher.attach(&manager);
        manager.enqueuePull(pullRemote1, pullDir);
        manager.enqueuePull(pullRemote2, pullDir);
        manager.start();

        const bool finished = waitFor([&watcher]() { return watcher.finished > 0; }, 60000);
        check(finished, QStringLiteral("C：pull 批量完成（60 秒内）"));
        settle(300);
        check(watcher.finished == 1, QStringLiteral("C：pull batchFinished 恰好一次"));
        check(watcher.completed == 2, QStringLiteral("C：两个 pull 任务完成（%1）")
                                          .arg(watcher.completed));
        check(fileMatches(QDir(storeDir).absoluteFilePath(pullRemote1),
                          QDir(pullDir).absoluteFilePath(pullRemote1)),
              QStringLiteral("C：pull 1MB 文件 SHA-256 一致"));
        check(fileMatches(QDir(storeDir).absoluteFilePath(pullRemote2),
                          QDir(pullDir).absoluteFilePath(pullRemote2)),
              QStringLiteral("C：pull 300KB 中文文件 SHA-256 一致"));

        // 大任务取消
        const QString cancelRemote = QStringLiteral("cancel_16mb.bin");
        check(writeRandomFile(QDir(storeDir).absoluteFilePath(cancelRemote),
                              16 * 1024 * 1024, &error),
              QStringLiteral("C：准备远端 16MB 文件"));

        BatchTransferManager cancelManager;
        cancelManager.setConfig(config);
        BatchWatcher cancelWatcher;
        cancelWatcher.attach(&cancelManager);

        const QString cancelId = cancelManager.enqueuePull(cancelRemote, pullDir);
        cancelManager.start();

        const qint64 cancelThreshold = 16LL * 1024 * 1024 * 15 / 100;
        const bool sawProgress = waitFor(
            [&cancelManager, cancelId, cancelThreshold]() {
                const BatchTask task = cancelManager.task(cancelId);
                return task.transferred >= cancelThreshold
                       || task.status == BatchTaskStatus::Completed
                       || task.status == BatchTaskStatus::Failed
                       || task.status == BatchTaskStatus::Cancelled;
            },
            15000);
        check(sawProgress, QStringLiteral("C：取消前观察到 pull 进度超过 15%"));
        check(cancelManager.task(cancelId).status == BatchTaskStatus::Running,
              QStringLiteral("C：取消前 pull 任务处于传输中"));

        cancelManager.cancelTask(cancelId);
        settle(300);
        const BatchTask cancelledTask = cancelManager.task(cancelId);
        check(cancelledTask.status == BatchTaskStatus::Cancelled,
              QStringLiteral("C：取消后任务状态 Cancelled"));
        check(!QFileInfo::exists(QDir(pullDir).absoluteFilePath(cancelRemote) + QStringLiteral(".part")),
              QStringLiteral("C：取消后本地 .part 已删除"));
        check(!QFileInfo::exists(QDir(pullDir).absoluteFilePath(cancelRemote)),
              QStringLiteral("C：取消后目标文件不存在"));
        settle(300);
        check(cancelWatcher.finished == 1,
              QStringLiteral("C：取消后 batchFinished 恰好一次（实际 %1）")
                  .arg(cancelWatcher.finished));
        check(cancelWatcher.cancelled == 1,
              QStringLiteral("C：统计中取消数为 1（实际 %1）").arg(cancelWatcher.cancelled));
    }

    // ============ 用例 D：服务端进度/完成信号 ============
    {
        note(QStringLiteral("===== 用例 D：服务端 sessionProgress / fileCompleted 信号 ====="));
        const QString sigName = QStringLiteral("sig_3mb.bin");
        const QString sigSource = QDir(sourceDir).absoluteFilePath(sigName);
        const qint64 sigSize = 3 * 1024 * 1024;
        QString error;
        check(writeRandomFile(sigSource, sigSize, &error), QStringLiteral("D：生成 3MB 随机文件"));

        int progressCount = 0;
        qint64 lastTransferred = -1;
        qint64 lastTotal = -1;
        bool monotonic = true;
        qint64 prevTransferred = -1;
        QString lastProgressName;
        int doneCount = 0;
        QString doneName;
        QString doneStatus;
        QString doneChecksum;
        qint64 doneSize = -1;

        QObject::connect(&server, &TransferServer::sessionProgress, &app,
                         [&](const QString &name, qint64 transferred, qint64 total) {
                             ++progressCount;
                             if (transferred < prevTransferred || transferred > total)
                                 monotonic = false;
                             prevTransferred = transferred;
                             lastTransferred = transferred;
                             lastTotal = total;
                             lastProgressName = name;
                         });
        QObject::connect(&server, &TransferServer::fileCompleted, &app,
                         [&](const QString &name, qint64 size, const QString &status,
                             const QString &checksum) {
                             ++doneCount;
                             doneName = name;
                             doneSize = size;
                             doneStatus = status;
                             doneChecksum = checksum;
                         });

        auto resetCounters = [&]() {
            progressCount = 0;
            lastTransferred = -1;
            lastTotal = -1;
            monotonic = true;
            prevTransferred = -1;
            lastProgressName.clear();
            doneCount = 0;
            doneName.clear();
            doneStatus.clear();
            doneChecksum.clear();
            doneSize = -1;
        };

        auto runClient = [&](CliOptions &opts, int timeoutMs) {
            opts.host = QStringLiteral("127.0.0.1");
            opts.targetPort = port;
            opts.timeoutSecs = 60;
            opts.chunkSize = 65536;
            TransferClient client(opts);
            int clientExit = -1;
            QObject::connect(&client, &TransferClient::finished, &app,
                             [&](int code, const QString &) { clientExit = code; });
            client.start();
            waitFor([&]() { return clientExit >= 0; }, timeoutMs);
            settle(200); // 等服务端会话收尾（断开前信号已同步发出，再兜底一拍）
            return clientExit;
        };

        // D1：正常推送 → 进度信号 + 成功完成信号
        resetCounters();
        CliOptions pushOpts;
        pushOpts.op = CliOptions::Op::Send;
        pushOpts.sourcePath = sigSource;
        pushOpts.destPath = sigName;
        pushOpts.overwrite = false;
        const int pushExit = runClient(pushOpts, 30000);
        check(pushExit == 0, QStringLiteral("D1：推送成功（退出码 %1）").arg(pushExit));
        check(progressCount >= 1,
              QStringLiteral("D1：sessionProgress 至少一次（实际 %1）").arg(progressCount));
        check(lastTotal == sigSize && lastTransferred == sigSize,
              QStringLiteral("D1：末次进度为 100%（%1/%2）").arg(lastTransferred).arg(lastTotal));
        check(monotonic, QStringLiteral("D1：进度单调递增且不越界"));
        check(lastProgressName == sigName,
              QStringLiteral("D1：进度信号文件名正确（%1）").arg(lastProgressName));
        check(doneCount == 1 && doneName == sigName && doneSize == sigSize
                  && doneStatus == QStringLiteral("成功") && doneChecksum == QStringLiteral("一致"),
              QStringLiteral("D1：fileCompleted 字段正确（%1/%2/%3/%4，共 %5 次）")
                  .arg(doneName)
                  .arg(doneSize)
                  .arg(doneStatus, doneChecksum)
                  .arg(doneCount));

        // D2：同名同内容再传 → 完成信号状态=跳过
        resetCounters();
        const int skipExit = runClient(pushOpts, 30000);
        check(skipExit == 0, QStringLiteral("D2：重复推送退出码 %1（哈希一致跳过）").arg(skipExit));
        check(doneCount == 1 && doneStatus == QStringLiteral("跳过")
                  && doneChecksum == QStringLiteral("一致"),
              QStringLiteral("D2：fileCompleted 状态=跳过（实际 %1/%2）")
                  .arg(doneStatus, doneChecksum));

        // D3：同名不同内容（不覆盖）→ 完成信号状态=失败
        resetCounters();
        check(writeRandomFile(sigSource, sigSize, &error),
              QStringLiteral("D3：改写源文件为不同内容"));
        const int rejectExit = runClient(pushOpts, 30000);
        check(rejectExit != 0, QStringLiteral("D3：同名不同内容被拒绝（退出码 %1）").arg(rejectExit));
        check(doneCount == 1 && doneStatus == QStringLiteral("失败"),
              QStringLiteral("D3：fileCompleted 状态=失败（实际 %1，sha256=%2）")
                  .arg(doneStatus, doneChecksum));

        // D4：pull 拉取 → 下发进度信号 + 完成信号
        resetCounters();
        CliOptions pullOpts;
        pullOpts.op = CliOptions::Op::Pull;
        pullOpts.remotePath = sigName; // 服务端 store 中仍是 D1 的原始内容
        pullOpts.destPath = QDir(pullDir).absoluteFilePath(QStringLiteral("sig_pull.bin"));
        pullOpts.overwrite = true;
        const int pullExit = runClient(pullOpts, 30000);
        check(pullExit == 0, QStringLiteral("D4：pull 成功（退出码 %1）").arg(pullExit));
        check(progressCount >= 1 && lastTransferred == sigSize && lastTotal == sigSize,
              QStringLiteral("D4：下发 sessionProgress 完整（%1 次，末次 %2/%3）")
                  .arg(progressCount)
                  .arg(lastTransferred)
                  .arg(lastTotal));
        check(doneCount == 1 && doneStatus == QStringLiteral("成功")
                  && doneChecksum == QStringLiteral("未校验") && doneName == sigName,
              QStringLiteral("D4：fileCompleted 状态=成功/未校验（实际 %1/%2）")
                  .arg(doneStatus, doneChecksum));
        check(QFileInfo(pullOpts.destPath).size() == sigSize,
              QStringLiteral("D4：pull 目标文件已落盘且大小正确"));
    }

    server.stop();

    fprintf(stdout, "\n===== 测试汇总 =====\n");
    fprintf(stdout, "PASS: %d  FAIL: %d\n", g_pass, g_fail);
    if (!g_failures.isEmpty()) {
        fprintf(stdout, "失败项：\n");
        for (const QString &item : g_failures)
            fprintf(stdout, "  - %s\n", qPrintable(item));
    }
    fflush(stdout);

    return g_fail == 0 ? 0 : 1;
}
