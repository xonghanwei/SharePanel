// P29 文件分发单元测试：分片规则与报文、清单与任务状态机、接收端落盘/去重/校验/提交。
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonObject>
#include <QStringList>
#include <QTemporaryDir>
#include <QTextStream>

#include "distchunk.h"
#include "distreceiver.h"
#include "disttask.h"

#include <cstdio>

namespace {

int g_checks = 0;
int g_failures = 0;

void report(bool ok, const QString &name, const QString &detail = QString())
{
    ++g_checks;
    if (ok) {
        QTextStream(stdout) << "  PASS  " << name << "\n";
        return;
    }
    ++g_failures;
    QTextStream(stdout) << "  FAIL  " << name;
    if (!detail.isEmpty())
        QTextStream(stdout) << "  (" << detail << ")";
    QTextStream(stdout) << "\n";
}

#define CHECK(cond) report((cond), QStringLiteral(#cond))
#define CHECK_MSG(cond, detail) report((cond), QStringLiteral(#cond), (detail))

void section(const QString &name)
{
    QTextStream(stdout) << "\n[" << name << "]\n";
}

QByteArray makeData(int size)
{
    QByteArray data(size, Qt::Uninitialized);
    for (int i = 0; i < size; ++i)
        data[i] = static_cast<char>((i * 31 + 7) & 0xFF);
    return data;
}

bool writeFile(const QString &path, const QByteArray &data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const bool ok = file.write(data) == data.size();
    file.close();
    return ok;
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return QByteArray();
    const QByteArray data = file.readAll();
    file.close();
    return data;
}

QString sha256Of(const QByteArray &data)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

/** 读取源文件的一个分片并编码为分片报文 */
bool chunkPacket(const QString &path, qint64 size, int chunkSize, int fid, quint32 index,
                 QByteArray *packet, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("源文件无法读取");
        return false;
    }
    QByteArray data;
    if (!DistChunk::readChunk(file, size, chunkSize, index, &data, error))
        return false;
    DistChunk::Header header;
    header.fid = static_cast<quint16>(fid);
    header.index = index;
    header.offset = static_cast<quint64>(index) * static_cast<quint64>(chunkSize);
    *packet = DistChunk::encode(header, data);
    return true;
}

/** 用 DistTask 生成一个只含 a.bin 的清单 */
DistManifest manifestFor(const QString &store, const QString &taskId, int chunkSize)
{
    DistTask task;
    QString error;
    if (!task.prepare(taskId, QStringLiteral("FS-20261212-SRC001"),
                      {QStringLiteral("a.bin")}, store, chunkSize, 262144, &error))
        return DistManifest();
    return task.manifest();
}

void testChunkMath()
{
    section(QStringLiteral("分片规则推导"));

    // 256 KiB 单包：留 10% 余量后按 4 KiB 对齐
    const int sized = DistChunk::maxDataBytesFor(262144, 60);
    CHECK(sized == 233472);
    CHECK(sized % 4096 == 0);
    CHECK(sized + DistChunk::kHeaderBytes + 60 + 7 <= 262144);
    CHECK(DistChunk::maxDataBytesFor(65536, 60) == 57344);
    // 单包过小无法容纳任何分片
    CHECK(DistChunk::maxDataBytesFor(1024, 60) == 0);
    CHECK(DistChunk::maxDataBytesFor(0, 0) == 0);

    CHECK(DistChunk::chunkCount(0, 131072) == 0);
    CHECK(DistChunk::chunkCount(131072, 131072) == 1);
    CHECK(DistChunk::chunkCount(131073, 131072) == 2);
    CHECK(DistChunk::chunkCount(200000, 65536) == 4);
    CHECK(DistChunk::chunkCount(1, 4096) == 1);
}

void testChunkCodec()
{
    section(QStringLiteral("分片报文编解码"));

    const QByteArray data = QByteArrayLiteral("hello-chunk-payload");
    DistChunk::Header header;
    header.fid = 3;
    header.index = 2;
    header.offset = 2 * 4096;
    const QByteArray packet = DistChunk::encode(header, data);
    CHECK(packet.size() == DistChunk::kHeaderBytes + data.size());

    DistChunk::Header decoded;
    QByteArray out;
    QString error;
    CHECK_MSG(DistChunk::decode(packet, &decoded, &out, &error), error);
    CHECK(decoded.fid == 3);
    CHECK(decoded.index == 2);
    CHECK(decoded.offset == static_cast<quint64>(2 * 4096));
    CHECK(out == data);

    // 数据被篡改：CRC32 必须能发现
    QByteArray tampered = packet;
    tampered[tampered.size() - 1] = static_cast<char>(tampered.at(tampered.size() - 1) ^ 0x5A);
    CHECK(!DistChunk::decode(tampered, &decoded, &out, &error));
    CHECK_MSG(error.contains(QStringLiteral("CRC")), error);

    // 魔数错误
    QByteArray badMagic = packet;
    badMagic[0] = 'X';
    CHECK(!DistChunk::decode(badMagic, &decoded, &out, &error));
    CHECK_MSG(error.contains(QStringLiteral("魔数")), error);

    // 报文过短
    CHECK(!DistChunk::decode(QByteArray(5, 'a'), &decoded, &out, &error));
    CHECK_MSG(error.contains(QStringLiteral("过短")), error);

    // 缺片区间压缩
    CHECK(DistChunk::compressRanges({3, 4, 5, 9, 11, 12}) == QStringLiteral("3-5,9,11-12"));
    CHECK(DistChunk::compressRanges({7}) == QStringLiteral("7"));
    CHECK(DistChunk::compressRanges({}).isEmpty());
}

void testWindowAdapt()
{
    section(QStringLiteral("发送窗口自适应（R2）"));

    DistTask task;
    task.setWindowSize(32);
    CHECK(task.maxWindow() == 32);
    // 样本不足（< 8）不动作
    task.adjustWindow(2, 2);
    CHECK(task.windowSize() == 32);
    // 高 NACK 率：收窄一半
    task.adjustWindow(4, 10);
    CHECK(task.windowSize() == 16);
    task.adjustWindow(4, 10);
    CHECK(task.windowSize() == 8); // 收窄下限
    task.adjustWindow(0, 10);
    CHECK(task.windowSize() == 8); // 已达下限不再收窄
    // 零 NACK：翻倍恢复，不超过本任务上限
    task.adjustWindow(10, 0);
    CHECK(task.windowSize() == 16);
    task.adjustWindow(10, 0);
    CHECK(task.windowSize() == 32);
    task.adjustWindow(10, 0);
    CHECK(task.windowSize() == 32);
    // 临界样本数
    DistTask edge;
    edge.setWindowSize(32);
    edge.adjustWindow(3, 4); // total=7，样本不足
    CHECK(edge.windowSize() == 32);
    edge.adjustWindow(3, 5); // total=8 全 NACK → 收窄
    CHECK(edge.windowSize() == 16);
}

void testReceiverBitmapResume(QTemporaryDir &work)
{
    section(QStringLiteral("接收检查点持久化与恢复（R1）"));

    QByteArray source(300000, 'A');
    for (int i = 0; i < source.size(); ++i)
        source[i] = static_cast<char>(i % 251);
    const QString path = QDir(work.path()).filePath(QStringLiteral("resume.bin"));
    CHECK(writeFile(path, source));
    DistTask task;
    QString prepareError;
    CHECK_MSG(task.prepare(QStringLiteral("task-resume-0001"), QStringLiteral("FS-20261212-SRC001"),
                           {QStringLiteral("resume.bin")}, work.path(), 131072, 262144,
                           &prepareError),
              prepareError);
    const DistManifest manifest = task.manifest();
    CHECK(manifest.files.size() == 1);
    CHECK(manifest.files.at(0).chunks == 3);

    // 第一阶段：新建接收器收前 2 片并落盘检查点
    {
        DistReceiver::Options options;
        options.storeRoot = work.path();
        DistReceiver receiver(options);
        QString error;
        CHECK_MSG(receiver.begin(manifest, &error), error);
        CHECK(!receiver.resumed());

        QFile sourceFile(path);
        CHECK(sourceFile.open(QIODevice::ReadOnly));
        for (int index = 0; index < 2; ++index) {
            QByteArray data;
            CHECK_MSG(DistChunk::readChunk(sourceFile, source.size(), 131072, index, &data, &error),
                      error);
            DistChunk::Header header;
            header.fid = 0;
            header.index = static_cast<quint32>(index);
            header.offset = static_cast<quint64>(index) * 131072;
            CHECK_MSG(receiver.onChunk(DistChunk::encode(header, data), &error), error);
        }
        CHECK(receiver.received() == 2);
        CHECK_MSG(receiver.saveBitmap(&error), error);
    }

    // 第二阶段：新对象从磁盘检查点恢复，补最后一片 → 提交 → meta 清理
    {
        DistReceiver::Options options;
        options.storeRoot = work.path();
        DistReceiver receiver(options);
        QString error;
        CHECK_MSG(receiver.begin(manifest, &error), error);
        CHECK_MSG(receiver.resumed(), QStringLiteral("应从检查点恢复"));

        CHECK(receiver.received() == 2);
        QFile sourceFile(path);
        CHECK(sourceFile.open(QIODevice::ReadOnly));
        QByteArray data;
        CHECK_MSG(DistChunk::readChunk(sourceFile, source.size(), 131072, 2, &data, &error), error);
        sourceFile.close(); // Windows 下 rename 目标不能被占用
        DistChunk::Header header;
        header.fid = 0;
        header.index = 2;
        header.offset = static_cast<quint64>(2) * 131072;
        CHECK_MSG(receiver.onChunk(DistChunk::encode(header, data), &error), error);

        CHECK_MSG(receiver.finish(&error), error);
        CHECK(receiver.committed());
        CHECK(receiver.committedPaths().size() == 1);

        QFile committed(path);
        CHECK(committed.open(QIODevice::ReadOnly));
        CHECK(committed.readAll() == source);

        // 提交成功后检查点已清理
        const QString metaPath = QDir(work.path()).absoluteFilePath(
            QStringLiteral(".fileserver/dist-recv/task-resume-0001.json"));
        CHECK(!QFile::exists(metaPath));
    }
}

void testReadChunkAndHash(QTemporaryDir &work)
{
    section(QStringLiteral("分片读取与全文件哈希"));

    const QByteArray source = makeData(300000);
    const QString path = QDir(work.path()).filePath(QStringLiteral("read.bin"));
    CHECK(writeFile(path, source));

    QFile file(path);
    CHECK(file.open(QIODevice::ReadOnly));
    const int chunkSize = 131072;
    CHECK(DistChunk::chunkCount(source.size(), chunkSize) == 3);

    QByteArray data;
    QString error;
    CHECK_MSG(DistChunk::readChunk(file, source.size(), chunkSize, 0, &data, &error), error);
    CHECK(data == source.mid(0, chunkSize));
    CHECK_MSG(DistChunk::readChunk(file, source.size(), chunkSize, 2, &data, &error), error);
    CHECK(data == source.mid(2 * chunkSize)); // 最后一片短于 chunkSize
    CHECK(!DistChunk::readChunk(file, source.size(), chunkSize, 3, &data, &error));
    CHECK_MSG(error.contains(QStringLiteral("越界")), error);

    error.clear();
    CHECK_MSG(DistChunk::sha256Hex(file, source.size(), &error) == sha256Of(source), error);
    file.close();
}

void testTaskAndManifest(QTemporaryDir &work)
{
    section(QStringLiteral("清单生成与任务状态机"));

    const QByteArray big = makeData(200000);
    const QByteArray small = makeData(1000);
    CHECK(writeFile(QDir(work.path()).filePath(QStringLiteral("a.bin")), big));
    CHECK(QDir(work.path()).mkpath(QStringLiteral("sub")));
    CHECK(writeFile(QDir(work.path()).filePath(QStringLiteral("sub/b.txt")), small));

    DistTask task;
    QString error;
    CHECK_MSG(task.prepare(QStringLiteral("task-p29-0001"), QStringLiteral("FS-20261212-SRC001"),
                           {QStringLiteral("a.bin"), QStringLiteral("sub/b.txt")}, work.path(),
                           65536, 262144, &error),
              error);
    CHECK(task.state() == DistState::Prepare);
    CHECK(task.manifest().files.size() == 2);
    CHECK(task.manifest().chunkSize == 65536);
    CHECK(task.manifest().files.at(0).sha256 == sha256Of(big));
    CHECK(task.manifest().files.at(0).chunks == 4);
    CHECK(task.manifest().files.at(1).path == QStringLiteral("sub/b.txt"));
    CHECK(task.manifest().files.at(1).chunks == 1);
    CHECK(task.totalChunks() == 5);

    // 清单 JSON 往返
    DistManifest restored;
    CHECK_MSG(DistManifest::fromJson(task.manifest().toJson(), &restored, &error), error);
    CHECK(restored.taskId == task.manifest().taskId);
    CHECK(restored.files.size() == 2);
    CHECK(restored.files.at(0).sha256 == task.manifest().files.at(0).sha256);

    // 非法流转必须被拒绝
    CHECK(!task.transition(DistState::Streaming, &error));
    CHECK_MSG(error.contains(QStringLiteral("非法状态流转")), error);

    // 合法链路
    CHECK(task.transition(DistState::Announce, &error));
    CHECK(task.transition(DistState::WaitJoin, &error));
    task.onJoin(3, 2, 1);
    CHECK(task.expectedNodes() == 3);
    CHECK(task.readyNodes() == 2);
    CHECK(task.skippedNodes() == 1);
    CHECK(task.transition(DistState::Streaming, &error));
    task.onChunkSent(0, 0);
    task.onChunkSent(0, 0); // 重复计量被忽略
    task.onChunkSent(0, 1);
    CHECK(task.sentChunks() == 2);
    task.onNack(2);
    task.bumpRetryRound();
    CHECK(task.nackedChunks() == 2);
    CHECK(task.retryRounds() == 1);

    // 发送窗口（15.9）：默认 32 片，排空后释放名额
    DistTask windowTask;
    CHECK_MSG(windowTask.prepare(QStringLiteral("task-p29-window"),
                                 QStringLiteral("FS-20261212-SRC001"), {QStringLiteral("a.bin")},
                                 work.path(), 65536, 262144, &error),
              error);
    CHECK(windowTask.windowSize() == 32);
    CHECK(windowTask.inflight() == 0);
    CHECK(windowTask.windowHasRoom());
    for (int i = 0; i < 32; ++i)
        windowTask.onChunkSent(0, static_cast<quint32>(i));
    CHECK(windowTask.inflight() == 32);
    CHECK(!windowTask.windowHasRoom());
    windowTask.onChunkSent(0, 0); // 重传不占窗口
    CHECK(windowTask.inflight() == 32);
    windowTask.onChunkDrained();
    CHECK(windowTask.inflight() == 31);
    CHECK(windowTask.windowHasRoom());
    windowTask.setWindowSize(8);
    CHECK(windowTask.windowSize() == 8);
    CHECK(windowTask.inflight() == 8); // 收窄窗口时在途数量被钳制
    windowTask.setWindowSize(0);
    CHECK(windowTask.windowSize() == 1); // 下限 1

    // 重传退避（15.5）：2 s → 4 s → 8 s，最多 3 轮
    CHECK(windowTask.retryDelayMs() == 2000);
    CHECK(windowTask.canRetry());
    windowTask.bumpRetryRound();
    CHECK(windowTask.retryDelayMs() == 4000);
    windowTask.bumpRetryRound();
    CHECK(windowTask.retryDelayMs() == 8000);
    windowTask.bumpRetryRound();
    CHECK(windowTask.retryDelayMs() == 8000);
    CHECK(!windowTask.canRetry());
    CHECK(task.transition(DistState::Settle, &error));
    CHECK(task.transition(DistState::Repair, &error));
    CHECK(task.transition(DistState::Settle, &error));
    CHECK(task.transition(DistState::Collect, &error));
    CHECK(task.transition(DistState::Done, &error));
    CHECK(distStateTerminal(task.state()));
    CHECK(!task.transition(DistState::Streaming, &error)); // 终态不可再流转

    // task.json 持久化与恢复
    const QString taskFile = QDir(work.path()).filePath(QStringLiteral("task.json"));
    CHECK_MSG(task.save(taskFile, &error), error);
    DistTask loaded;
    CHECK_MSG(loaded.load(taskFile, &error), error);
    CHECK(loaded.state() == DistState::Done);
    CHECK(loaded.manifest().taskId == task.manifest().taskId);
    CHECK(loaded.sentChunks() == 2);
    CHECK(loaded.retryRounds() == 1);

    // 分片超单包上限
    DistTask oversize;
    CHECK(!oversize.prepare(QStringLiteral("task-oversize"), QStringLiteral("FS-X"),
                            {QStringLiteral("a.bin")}, work.path(), 300000, 65536, &error));
    CHECK_MSG(error.contains(QStringLiteral("单包上限")), error);

    // 路径越界
    DistTask escape;
    CHECK(!escape.prepare(QStringLiteral("task-escape"), QStringLiteral("FS-X"),
                          {QStringLiteral("../evil.bin")}, work.path(), 65536, 262144, &error));
    CHECK_MSG(error.contains(QStringLiteral("越界")), error);

    // 分片过小
    DistTask tiny;
    CHECK(!tiny.prepare(QStringLiteral("task-tiny"), QStringLiteral("FS-X"),
                        {QStringLiteral("a.bin")}, work.path(), 1024, 262144, &error));
    CHECK_MSG(error.contains(QStringLiteral("过小")), error);
}

void testReceiverFlow(QTemporaryDir &sourceDir, QTemporaryDir &recvDir)
{
    section(QStringLiteral("接收端：乱序写入、去重、NACK、校验与提交"));

    const QByteArray big = makeData(200000);
    const QString sourcePath = QDir(sourceDir.path()).filePath(QStringLiteral("a.bin"));
    CHECK(writeFile(sourcePath, big));
    const DistManifest manifest =
        manifestFor(sourceDir.path(), QStringLiteral("task-p29-recv1"), 65536);
    CHECK(manifest.files.size() == 1);

    DistReceiver::Options options;
    options.storeRoot = recvDir.path();
    DistReceiver receiver(options);
    QString error;
    CHECK_MSG(receiver.begin(manifest, &error), error);
    CHECK(receiver.active());
    CHECK(receiver.totalChunks() == 4);
    CHECK(receiver.received() == 0);
    CHECK(receiver.hasHole());

    // 先发 0/1/3，缺 2
    for (quint32 index : {0u, 1u, 3u}) {
        QByteArray packet;
        CHECK_MSG(chunkPacket(sourcePath, big.size(), 65536, 0, index, &packet, &error), error);
        CHECK_MSG(receiver.onChunk(packet, &error), error);
    }
    CHECK(receiver.received() == 3);
    CHECK(receiver.hasHole());
    CHECK(receiver.rangesFor(0) == QStringLiteral("2"));
    const QString nack = receiver.nackPayload(1);
    CHECK_MSG(nack.contains(QStringLiteral("\"ranges\":\"2\"")), nack);
    CHECK_MSG(nack.contains(QStringLiteral("\"round\":1")), nack);

    // 补齐 + 重复包丢弃
    for (quint32 index : {2u, 2u}) {
        QByteArray packet;
        CHECK_MSG(chunkPacket(sourcePath, big.size(), 65536, 0, index, &packet, &error), error);
        CHECK_MSG(receiver.onChunk(packet, &error), error);
    }
    CHECK(receiver.received() == 4);
    CHECK(receiver.duplicateDropped() == 1);
    CHECK(!receiver.hasHole());

    CHECK_MSG(receiver.finish(&error), error);
    CHECK(receiver.committed());
    CHECK(!receiver.active());
    CHECK(receiver.committedPaths().size() == 1);

    const QString finalPath = QDir(recvDir.path()).filePath(QStringLiteral("a.bin"));
    CHECK(QFile::exists(finalPath));
    CHECK(!QFile::exists(finalPath + QStringLiteral(".part")));
    CHECK(readFile(finalPath) == big);
}

void testReceiverCorruption(QTemporaryDir &sourceDir, QTemporaryDir &recvDir)
{
    section(QStringLiteral("接收端：损坏分片与缺片"));

    const QByteArray big = makeData(200000);
    const QString sourcePath = QDir(sourceDir.path()).filePath(QStringLiteral("a.bin"));
    CHECK(writeFile(sourcePath, big));
    const DistManifest manifest =
        manifestFor(sourceDir.path(), QStringLiteral("task-p29-recv2"), 65536);

    DistReceiver::Options options;
    options.storeRoot = recvDir.path();
    DistReceiver receiver(options);
    QString error;
    CHECK_MSG(receiver.begin(manifest, &error), error);

    QByteArray packet;
    CHECK(chunkPacket(sourcePath, big.size(), 65536, 0, 0, &packet, &error));

    // 数据被篡改
    QByteArray tampered = packet;
    tampered[tampered.size() - 1] = static_cast<char>(tampered.at(tampered.size() - 1) ^ 0x11);
    CHECK(!receiver.onChunk(tampered, &error));
    CHECK_MSG(error.contains(QStringLiteral("CRC")), error);
    CHECK(receiver.corruptDropped() == 1);

    // offset 与 index 不一致
    DistChunk::Header header;
    header.fid = 0;
    header.index = 1;
    header.offset = static_cast<quint64>(1 * 65536) + 1;
    const QByteArray badOffset =
        DistChunk::encode(header, big.mid(65536, 65536));
    CHECK(!receiver.onChunk(badOffset, &error));
    CHECK_MSG(error.contains(QStringLiteral("偏移")), error);

    // 长度不符（把非末片截短）
    DistChunk::Header shortHeader;
    shortHeader.fid = 0;
    shortHeader.index = 0;
    shortHeader.offset = 0;
    const QByteArray shortPacket = DistChunk::encode(shortHeader, big.mid(0, 1024));
    CHECK(!receiver.onChunk(shortPacket, &error));
    CHECK_MSG(error.contains(QStringLiteral("长度")), error);

    // 仍有缺片时 finish 必须失败
    CHECK(!receiver.finish(&error));
    CHECK_MSG(error.contains(QStringLiteral("缺失")), error);
    receiver.cancel();
}

void testReceiverHashMismatch(QTemporaryDir &sourceDir, QTemporaryDir &recvDir)
{
    section(QStringLiteral("接收端：SHA-256 校验失败"));

    const QByteArray big = makeData(100000);
    const QString sourcePath = QDir(sourceDir.path()).filePath(QStringLiteral("a.bin"));
    CHECK(writeFile(sourcePath, big));

    DistManifest manifest =
        manifestFor(sourceDir.path(), QStringLiteral("task-p29-recv3"), 65536);
    CHECK(manifest.files.size() == 1);
    // 篡改清单里的哈希：接收端落盘内容正确，但校验值对不上
    manifest.files[0].sha256[0] = manifest.files[0].sha256.at(0) == QLatin1Char('0')
                                      ? QLatin1Char('1')
                                      : QLatin1Char('0');

    DistReceiver::Options options;
    options.storeRoot = recvDir.path();
    DistReceiver receiver(options);
    QString error;
    CHECK_MSG(receiver.begin(manifest, &error), error);

    for (quint32 index = 0; index < 2; ++index) {
        QByteArray packet;
        CHECK_MSG(chunkPacket(sourcePath, big.size(), 65536, 0, index, &packet, &error), error);
        CHECK_MSG(receiver.onChunk(packet, &error), error);
    }
    CHECK(!receiver.finish(&error));
    CHECK_MSG(error.contains(QStringLiteral("校验")), error);
    CHECK(!receiver.committed());

    const QString finalPath = QDir(recvDir.path()).filePath(QStringLiteral("a.bin"));
    CHECK(!QFile::exists(finalPath)); // 校验失败不得覆盖目标文件
    CHECK(QFile::exists(finalPath + QStringLiteral(".part"))); // 保留供排障
    receiver.cancel();
}

void testReceiverSandboxAndCancel(QTemporaryDir &sourceDir, QTemporaryDir &recvDir)
{
    section(QStringLiteral("接收端：路径沙箱与取消"));

    const QByteArray data = makeData(5000);
    CHECK(writeFile(QDir(sourceDir.path()).filePath(QStringLiteral("a.bin")), data));
    DistManifest manifest =
        manifestFor(sourceDir.path(), QStringLiteral("task-p29-recv4"), 4096);
    CHECK(manifest.files.size() == 1);

    DistReceiver::Options options;
    options.storeRoot = recvDir.path();

    // 越界路径在 begin 阶段被拒绝
    DistManifest escape = manifest;
    escape.files[0].path = QStringLiteral("../evil.bin");
    DistReceiver blocked(options);
    QString error;
    CHECK(!blocked.begin(escape, &error));
    CHECK_MSG(error.contains(QStringLiteral("越界")), error);

    DistManifest absolute = manifest;
    absolute.files[0].path = QStringLiteral("C:/evil.bin");
    CHECK(!blocked.begin(absolute, &error));

    // 正常开始后取消：.part 必须清理
    DistReceiver receiver(options);
    CHECK_MSG(receiver.begin(manifest, &error), error);
    QByteArray packet;
    CHECK_MSG(chunkPacket(QDir(sourceDir.path()).filePath(QStringLiteral("a.bin")), data.size(),
                          4096, 0, 0, &packet, &error),
              error);
    CHECK_MSG(receiver.onChunk(packet, &error), error);
    const QString finalPath = QDir(recvDir.path()).filePath(QStringLiteral("a.bin"));
    CHECK(QFile::exists(finalPath + QStringLiteral(".part")));
    receiver.cancel();
    CHECK(!receiver.active());
    CHECK(!QFile::exists(finalPath + QStringLiteral(".part")));
    CHECK(!QFile::exists(finalPath));
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("P29UnitTest"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));

    QTemporaryDir work;
    QTemporaryDir sourceDir;
    QTemporaryDir recvDir;
    QTemporaryDir recvDir2;
    QTemporaryDir recvDir3;
    QTemporaryDir recvDir4;

    testChunkMath();
    testChunkCodec();
    testReadChunkAndHash(work);
    testTaskAndManifest(work);
    testWindowAdapt();
    testReceiverBitmapResume(work);
    testReceiverFlow(sourceDir, recvDir);
    testReceiverCorruption(sourceDir, recvDir2);
    testReceiverHashMismatch(sourceDir, recvDir3);
    testReceiverSandboxAndCancel(sourceDir, recvDir4);

    QTextStream(stdout) << "\n通过 " << (g_checks - g_failures) << " 项，失败 " << g_failures
                        << " 项（共 " << g_checks << " 项）\n";
    return g_failures == 0 ? 0 : 1;
}
