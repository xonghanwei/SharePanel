#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTextStream>

#include "fileservice.h"
#include "log.h"
#include "protocol.h"

#include <cstdio>
#include <limits>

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

QString sha256Hex(const QByteArray &data)
{
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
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
    return file.readAll();
}

QString section(const QString &name)
{
    QTextStream(stdout) << "\n[" << name << "]\n";
    return name;
}

void testCrc32()
{
    section(QStringLiteral("CRC32"));

    CHECK(Protocol::crc32(QByteArray()) == 0x00000000u);
    CHECK(Protocol::crc32(QByteArray("123456789")) == 0xCBF43926u);
    CHECK(Protocol::crc32(QByteArray("The quick brown fox jumps over the lazy dog")) == 0x414FA339u);
    CHECK(Protocol::crc32Hex(QByteArray("123456789")) == QStringLiteral("cbf43926"));
    CHECK(Protocol::crc32Matches(QByteArray("123456789"), QStringLiteral("CBF43926")));

    Protocol::Crc32 incremental;
    incremental.update(QByteArray("1234"));
    incremental.update(QByteArray("56789"));
    CHECK(incremental.value() == 0xCBF43926u);
    incremental.reset();
    CHECK(incremental.value() == 0x00000000u);
}

void testProtocolFrames()
{
    section(QStringLiteral("Protocol frames"));

    const QString id = QStringLiteral("fs-1a2b3c4d");
    const QString sha = sha256Hex(QByteArray("payload"));
    const QJsonObject request = Protocol::requestMessage(2, id, QStringLiteral("send"),
                                                         QStringLiteral("a/b.bin"), 7, sha, 0,
                                                         true, false, 65536);
    const QByteArray encoded = Protocol::encode(request);
    CHECK(encoded.endsWith('\n'));

    bool ok = false;
    const QJsonObject decoded = Protocol::decode(encoded.left(encoded.size() - 1), &ok);
    CHECK(ok);
    CHECK(decoded.value(QStringLiteral("t")).toString() == QStringLiteral("req"));
    CHECK(decoded.value(QStringLiteral("v")).toInt() == 2);
    CHECK(decoded.value(QStringLiteral("id")).toString() == id);
    CHECK(decoded.value(QStringLiteral("path")).toString() == QStringLiteral("a/b.bin"));
    CHECK(static_cast<qint64>(decoded.value(QStringLiteral("size")).toDouble()) == 7);
    CHECK(decoded.value(QStringLiteral("chunk")).toInt() == 65536);

    const QJsonObject ready = Protocol::readyMessage(2, id, 7, sha, 1024, 65536);
    CHECK(ready.value(QStringLiteral("v")).toInt() == 2);
    CHECK(static_cast<qint64>(ready.value(QStringLiteral("offset")).toDouble()) == 1024);

    const QByteArray payload("frame");
    const QJsonObject data = Protocol::dataMessage(3, 2048, payload.size(),
                                                   Protocol::crc32(payload));
    CHECK(data.value(QStringLiteral("crc32")).toString() == Protocol::crc32Hex(payload));
    CHECK(data.value(QStringLiteral("len")).toInt() == payload.size());

    const QJsonObject beat = Protocol::beatMessage(id, QStringLiteral("verify"), 4, 10);
    CHECK(beat.value(QStringLiteral("stage")).toString() == QStringLiteral("verify"));

    const QJsonObject done = Protocol::doneMessage(id, 7, sha, 1);
    CHECK(done.value(QStringLiteral("frames")).toInt() == 1);

    const QJsonObject okFrame = Protocol::okMessage(id, 7, sha, false, true);
    CHECK(okFrame.value(QStringLiteral("verified")).toBool());

    const QJsonObject error = Protocol::errorMessage(id, QStringLiteral("busy_file"),
                                                    QStringLiteral("locked"), true);
    CHECK(error.value(QStringLiteral("retryable")).toBool());

    const QJsonObject cancel = Protocol::cancelMessage(id, QStringLiteral("shutdown"));
    CHECK(cancel.value(QStringLiteral("t")).toString() == QStringLiteral("cancel"));

    bool badOk = true;
    Protocol::decode(QByteArray("not json"), &badOk);
    CHECK(!badOk);

    CHECK(Protocol::isRetryable(QStringLiteral("busy_file")));
    CHECK(Protocol::isRetryable(QStringLiteral("timeout")));
    CHECK(Protocol::isRetryable(QStringLiteral("hash_mismatch")));
    CHECK(!Protocol::isRetryable(QStringLiteral("exists")));
    CHECK(!Protocol::isRetryable(QStringLiteral("bad_request")));

    CHECK(Protocol::newId().startsWith(QStringLiteral("fs-")));
}

void testMeta(const QString &dir)
{
    section(QStringLiteral("PartMeta"));

    const QString finalPath = dir + QStringLiteral("/meta.bin");
    CHECK(FileService::partPathFor(finalPath) == finalPath + QStringLiteral(".part"));
    CHECK(FileService::metaPathFor(finalPath) == finalPath + QStringLiteral(".part.meta"));

    FileService::PartMeta meta;
    meta.size = 12345;
    meta.sha256 = sha256Hex(QByteArray("meta"));
    meta.chunk = 65536;
    meta.verified = 4096;

    QString error;
    CHECK_MSG(FileService::writeMeta(finalPath, meta, &error), error);

    FileService::PartMeta loaded;
    CHECK_MSG(FileService::readMeta(finalPath, &loaded, &error), error);
    CHECK(loaded.size == 12345);
    CHECK(loaded.sha256 == meta.sha256);
    CHECK(loaded.chunk == 65536);
    CHECK(loaded.verified == 4096);
    CHECK(loaded.updated.isValid());

    CHECK(writeFile(FileService::metaPathFor(finalPath), QByteArray("garbage")));
    CHECK(!FileService::readMeta(finalPath, &loaded, &error));
}

void testPlanResume(const QString &dir)
{
    section(QStringLiteral("planResume"));

    const QByteArray content(100, 'A');
    const QByteArray otherContent(100, 'B');
    const QString expectedSha = sha256Hex(content);
    const qint64 expectedSize = content.size();

    auto prepare = [&](const QString &name, const QByteArray &partData, qint64 verified,
                       const QString &sha = QString(), qint64 size = -1) {
        const QString finalPath = dir + QLatin1Char('/') + name;
        QFile::remove(FileService::partPathFor(finalPath));
        QFile::remove(FileService::metaPathFor(finalPath));
        QFile::remove(finalPath);
        writeFile(FileService::partPathFor(finalPath), partData);
        FileService::PartMeta meta;
        meta.size = size >= 0 ? size : expectedSize;
        meta.sha256 = sha.isEmpty() ? expectedSha : sha;
        meta.chunk = 65536;
        meta.verified = verified;
        QString error;
        FileService::writeMeta(finalPath, meta, &error);
        return finalPath;
    };

    FileService::ResumePlan plan;
    QString error;

    // 无 .part：从 0 开始
    {
        const QString path = dir + QStringLiteral("/no_part.bin");
        QFile::remove(FileService::partPathFor(path));
        QFile::remove(FileService::metaPathFor(path));
        CHECK_MSG(FileService::planResume(path, expectedSize, expectedSha, true, &plan, &error),
                  error);
        CHECK(plan.action == FileService::ResumePlan::Action::StartFromZero);
        CHECK(plan.offset == 0);
    }

    // 禁用续传：删除残留
    {
        const QString path = prepare(QStringLiteral("disabled.bin"), content.left(40), 40);
        CHECK_MSG(FileService::planResume(path, expectedSize, expectedSha, false, &plan, &error),
                  error);
        CHECK(plan.action == FileService::ResumePlan::Action::StartFromZero);
        CHECK(!QFileInfo::exists(FileService::partPathFor(path)));
    }

    // 有效续传
    {
        const QString path = prepare(QStringLiteral("resume.bin"), content.left(40), 40);
        CHECK_MSG(FileService::planResume(path, expectedSize, expectedSha, true, &plan, &error),
                  error);
        CHECK(plan.action == FileService::ResumePlan::Action::Resume);
        CHECK(plan.offset == 40);
        CHECK(FileService::fileSize(FileService::partPathFor(path)) == 40);
    }

    // 实际文件比 meta 记录更长：截断到 verified
    {
        const QString path = prepare(QStringLiteral("truncate.bin"), content.left(60), 40);
        CHECK_MSG(FileService::planResume(path, expectedSize, expectedSha, true, &plan, &error),
                  error);
        CHECK(plan.action == FileService::ResumePlan::Action::Resume);
        CHECK(plan.offset == 40);
        CHECK(FileService::fileSize(FileService::partPathFor(path)) == 40);
    }

    // 实际文件比 meta 记录更短：以实际大小为准
    {
        const QString path = prepare(QStringLiteral("short.bin"), content.left(20), 40);
        CHECK_MSG(FileService::planResume(path, expectedSize, expectedSha, true, &plan, &error),
                  error);
        CHECK(plan.action == FileService::ResumePlan::Action::Resume);
        CHECK(plan.offset == 20);
        CHECK(FileService::fileSize(FileService::partPathFor(path)) == 20);
    }

    // meta 哈希不匹配：重置
    {
        const QString path = prepare(QStringLiteral("sha_mismatch.bin"), content.left(40), 40,
                                     sha256Hex(otherContent));
        CHECK_MSG(FileService::planResume(path, expectedSize, expectedSha, true, &plan, &error),
                  error);
        CHECK(plan.action == FileService::ResumePlan::Action::StartFromZero);
        CHECK(!QFileInfo::exists(FileService::partPathFor(path)));
    }

    // meta 大小不匹配：重置
    {
        const QString path = prepare(QStringLiteral("size_mismatch.bin"), content.left(40), 40,
                                     QString(), expectedSize + 1);
        CHECK_MSG(FileService::planResume(path, expectedSize, expectedSha, true, &plan, &error),
                  error);
        CHECK(plan.action == FileService::ResumePlan::Action::StartFromZero);
        CHECK(!QFileInfo::exists(FileService::partPathFor(path)));
    }

    // .part 完整且哈希一致：直接完成
    {
        const QString path = prepare(QStringLiteral("complete.bin"), content, expectedSize);
        CHECK_MSG(FileService::planResume(path, expectedSize, expectedSha, true, &plan, &error),
                  error);
        CHECK(plan.action == FileService::ResumePlan::Action::AlreadyComplete);
        CHECK(plan.offset == expectedSize);
    }

    // .part 完整但内容错误：重置为 0
    {
        const QString path = prepare(QStringLiteral("complete_bad.bin"), otherContent,
                                     expectedSize);
        CHECK_MSG(FileService::planResume(path, expectedSize, expectedSha, true, &plan, &error),
                  error);
        CHECK(plan.action == FileService::ResumePlan::Action::StartFromZero);
        CHECK(FileService::fileSize(FileService::partPathFor(path)) == 0);
    }

    // meta 损坏：删除残留后重置
    {
        const QString path = prepare(QStringLiteral("bad_meta.bin"), content.left(40), 40);
        CHECK(writeFile(FileService::metaPathFor(path), QByteArray("{broken")));
        CHECK_MSG(FileService::planResume(path, expectedSize, expectedSha, true, &plan, &error),
                  error);
        CHECK(plan.action == FileService::ResumePlan::Action::StartFromZero);
        CHECK(!QFileInfo::exists(FileService::partPathFor(path)));
    }

    // 空文件完整：直接完成
    {
        const QString path = dir + QStringLiteral("/empty.bin");
        QFile::remove(path);
        const QString emptySha = sha256Hex(QByteArray());
        writeFile(FileService::partPathFor(path), QByteArray());
        FileService::PartMeta meta;
        meta.size = 0;
        meta.sha256 = emptySha;
        meta.chunk = 65536;
        meta.verified = 0;
        FileService::writeMeta(path, meta, &error);
        CHECK_MSG(FileService::planResume(path, 0, emptySha, true, &plan, &error), error);
        CHECK(plan.action == FileService::ResumePlan::Action::AlreadyComplete);
    }
}

void testCommit(const QString &dir)
{
    section(QStringLiteral("commitPart"));

    const QString partPath = dir + QStringLiteral("/commit.part");
    const QString finalPath = dir + QStringLiteral("/commit.bin");
    QFile::remove(partPath);
    QFile::remove(finalPath);

    writeFile(partPath, QByteArray("new-content"));
    QString error;
    CHECK_MSG(FileService::commitPart(partPath, finalPath, false, &error)
                  == FileService::CommitStatus::Ok, error);
    CHECK(readFile(finalPath) == QByteArray("new-content"));
    CHECK(!QFileInfo::exists(partPath));

    // 目标已存在且不允许覆盖
    writeFile(partPath, QByteArray("other-content"));
    CHECK(FileService::commitPart(partPath, finalPath, false, &error)
          == FileService::CommitStatus::Exists);
    CHECK(readFile(finalPath) == QByteArray("new-content"));
    CHECK(QFileInfo::exists(partPath));

    // 允许覆盖
    CHECK_MSG(FileService::commitPart(partPath, finalPath, true, &error)
                  == FileService::CommitStatus::Ok, error);
    CHECK(readFile(finalPath) == QByteArray("other-content"));
    CHECK(!QFileInfo::exists(partPath));

    // 临时文件不存在
    CHECK(FileService::commitPart(dir + QStringLiteral("/missing.part"), finalPath, true, &error)
          == FileService::CommitStatus::IoError);
}

void testPaths(const QString &dir)
{
    section(QStringLiteral("paths"));

    QString root;
    QString error;
    CHECK_MSG(FileService::ensureStoreDir(dir + QStringLiteral("/store"), &root, &error), error);
    CHECK(!root.isEmpty());

    QString resolved;
    CHECK_MSG(FileService::resolveRemotePath(root, QStringLiteral("sub/a.bin"), false, &resolved,
                                             &error), error);
    CHECK(QDir::isAbsolutePath(resolved));

    CHECK(!FileService::resolveRemotePath(root, QStringLiteral("D:/escape.bin"), false, &resolved,
                                          &error));
    CHECK(!FileService::resolveRemotePath(root, QStringLiteral("/escape.bin"), false, &resolved,
                                          &error));
    CHECK(!FileService::resolveRemotePath(root, QStringLiteral("C:relative.bin"), false, &resolved,
                                          &error));
    CHECK(!FileService::resolveRemotePath(root, QStringLiteral("../escape.bin"), false, &resolved,
                                          &error));
    CHECK(!FileService::resolveRemotePath(root, QStringLiteral("a/../../escape.bin"), false,
                                          &resolved, &error));
    CHECK(!FileService::resolveRemotePath(root, QString(), false, &resolved, &error));

    CHECK_MSG(FileService::resolveRemotePath(root, QStringLiteral("sub/a.bin"), true, &resolved,
                                             &error), error);

    CHECK_MSG(FileService::resolveRemotePath(root, QStringLiteral("deep/nested/file.bin"), false,
                                             &resolved, &error), error);
    CHECK_MSG(FileService::ensureParentDir(resolved, &error), error);
    CHECK(QFileInfo::exists(QFileInfo(resolved).absolutePath()));

    CHECK(!FileService::ensureStoreDir(QString(), &root, &error));
}

void testHashAndDisk(const QString &dir)
{
    section(QStringLiteral("sha256 / disk / sync"));

    const QString path = dir + QStringLiteral("/hash.bin");
    writeFile(path, QByteArray("abc"));

    QString hash;
    QString error;
    CHECK_MSG(FileService::computeSha256(path, &hash, &error), error);
    CHECK(hash == QStringLiteral("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));

    const QString emptyPath = dir + QStringLiteral("/hash_empty.bin");
    writeFile(emptyPath, QByteArray());
    CHECK_MSG(FileService::computeSha256(emptyPath, &hash, &error), error);
    CHECK(hash == QStringLiteral("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));

    const QString bigPath = dir + QStringLiteral("/hash_big.bin");
    writeFile(bigPath, QByteArray(5 * 1024 * 1024, 'x'));
    int calls = 0;
    const bool cancelled = FileService::computeSha256(
        bigPath, &hash, &error, [&calls](qint64, qint64) {
            ++calls;
            return false;
        });
    CHECK(!cancelled);
    CHECK(calls >= 1);
    CHECK(error.contains(QStringLiteral("已取消")));

    CHECK(FileService::checkDiskSpace(dir, 1024, &error));
    CHECK(!FileService::checkDiskSpace(dir, std::numeric_limits<qint64>::max(), &error));

    const QString syncPath = dir + QStringLiteral("/sync.bin");
    QFile syncFile(syncPath);
    CHECK(syncFile.open(QIODevice::WriteOnly));
    CHECK(syncFile.write("sync") == 4);
    CHECK_MSG(FileService::syncFile(syncFile, &error), error);
    syncFile.close();

    CHECK(FileService::fileSize(QStringLiteral("/definitely/not/exists")) == -1);
}

void testLogScopes()
{
    section(QStringLiteral("log scopes"));

    CHECK(Log::listenerScope() == QStringLiteral("L"));
    CHECK(Log::sessionScope(QStringLiteral("fs-1a2b3c4d")) == QStringLiteral("S:1a2b3c4d"));
    CHECK(Log::sessionScope(QString()) == QStringLiteral("S:unknown"));
    CHECK(Log::taskScope(1) == QStringLiteral("T:01"));
    CHECK(Log::taskScope(12) == QStringLiteral("T:12"));

    Log::setVerbose(false);
    CHECK(!Log::verbose());
    Log::setVerbose(true);
    CHECK(Log::verbose());
    Log::setVerbose(false);
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QTextStream(stdout) << "P1 SELFTEST (protocol / fileservice / log)\n";

    QTemporaryDir temp;
    if (!temp.isValid()) {
        QTextStream(stderr) << "cannot create temp dir\n";
        return 2;
    }

    testCrc32();
    testProtocolFrames();
    testMeta(temp.path());
    testPlanResume(temp.path());
    testCommit(temp.path());
    testPaths(temp.path());
    testHashAndDisk(temp.path());
    testLogScopes();

    QTextStream(stdout) << "\nP1 SELFTEST: " << (g_checks - g_failures) << " passed, "
                        << g_failures << " failed, " << g_checks << " checks\n";
    return g_failures == 0 ? 0 : 1;
}
