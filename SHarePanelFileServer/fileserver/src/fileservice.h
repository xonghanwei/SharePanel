#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QString>

#include <functional>

class QFile;

/**
 * 文件服务：命名、续传元数据、哈希、路径沙箱、原子提交。
 * 只做本地文件操作，不感知 socket 与协议状态。
 */
namespace FileService {

/** <目标文件>.part */
QString partPathFor(const QString &finalPath);
/** <目标文件>.part.meta */
QString metaPathFor(const QString &finalPath);

/**
 * 块级续传位图：每块 1 bit，位序 LSB-first（第 i 块 = bits[i/8] 的 i%8 位）。
 * 块大小由文件大小推导，块数上限 kMaxBlocksPerFile。
 */
struct BlockMap {
    qint64 size = 0;
    qint64 blockSize = 0;
    qint64 blockCount = 0;
    QByteArray bits;
};

constexpr qint64 kMinBlockSize = 1024LL * 1024;
constexpr qint64 kMaxBlocksPerFile = 16384;

/** 依据文件大小选择块大小：>=1 MiB，且块数不超过 kMaxBlocksPerFile */
qint64 blockSizeFor(qint64 size);
BlockMap makeBlockMap(qint64 size, qint64 blockSize = 0);
/** 把前缀 [0, prefixBytes) 覆盖到的完整块标记为已完成 */
void markBlocksUpTo(BlockMap &map, qint64 prefixBytes);

qint64 blockOffset(const BlockMap &map, qint64 index);
qint64 blockLength(const BlockMap &map, qint64 index);
bool blockComplete(const BlockMap &map, qint64 index);
void setBlockComplete(BlockMap &map, qint64 index);
qint64 completeBlockCount(const BlockMap &map);
qint64 completeBytes(const BlockMap &map);
/** 从 0 开始连续完成的字节数（对应旧版 ready.offset 语义） */
qint64 contiguousBytes(const BlockMap &map);
/** 第一个未完成块下标；全部完成返回 blockCount */
qint64 firstIncompleteBlock(const BlockMap &map);
/** 全部块完成 */
bool allBlocksComplete(const BlockMap &map);

/** 位图 → 十六进制字符串（用于握手与元数据） */
QString encodeBlocks(const BlockMap &map);
/** 十六进制字符串 → 位图；长度或字符非法返回 false */
bool decodeBlocks(const QString &hex, BlockMap *map);

/** 续传元数据；写入采用 QSaveFile 原子替换 */
struct PartMeta {
    int v = 3;
    qint64 size = -1;
    QString sha256;
    int chunk = 65536;
    qint64 verified = 0;   ///< 连续前缀（兼容字段）
    qint64 blockSize = 0;  ///< v3：块大小
    QString blocks;        ///< v3：十六进制位图
    QDateTime updated;
};

bool readMeta(const QString &finalPath, PartMeta *meta, QString *error);
bool writeMeta(const QString &finalPath, const PartMeta &meta, QString *error);

/** 续传决策 */
struct ResumePlan {
    enum class Action { StartFromZero, Resume, AlreadyComplete };
    Action action = Action::StartFromZero;
    qint64 offset = 0;       ///< 连续前缀（旧版语义，v3 用于兼容字段）
    qint64 partSize = 0;
    BlockMap map;            ///< 块模式下的位图（含块大小与完成情况）
    QString reason;
};

/**
 * 校验 .part 与 .part.meta 并做出续传决策。
 * 可能会删除/截断/扩展 .part、重写 meta；调用方无需再判断。
 *   blockMode=true ：保留空洞，按块位图续传（v3）；
 *   blockMode=false：沿用顺序续传，把 .part 截断到连续前缀。
 * 返回 false 表示文件系统操作失败（error 非空）。
 */
bool planResume(const QString &finalPath, qint64 expectedSize, const QString &expectedSha256,
                bool allowResume, bool blockMode, ResumePlan *plan, QString *error);

/** 分块计算 SHA-256；progress 返回 false 时中止并置 error 为“已取消” */
using ProgressFn = std::function<bool(qint64 done, qint64 total)>;
bool computeSha256(const QString &path, QString *hash, QString *error,
                   const ProgressFn &progress = ProgressFn());

/**
 * 将请求路径解析为本机实际路径：
 *   allowAny=false：必须是 store-dir 内的相对路径，拒绝绝对路径、越界与符号链接逃逸；
 *   allowAny=true：按原样解析为绝对路径。
 */
bool resolveRemotePath(const QString &storeDir, const QString &requested, bool allowAny,
                       QString *resolved, QString *error);

/** 确保 store-dir 存在并返回其规范化绝对路径 */
bool ensureStoreDir(const QString &dir, QString *resolved, QString *error);

bool ensureParentDir(const QString &path, QString *error);
bool removeIfExists(const QString &path, QString *error);
/** 删除 .part 与 .part.meta */
bool removePartFiles(const QString &finalPath, QString *error);
bool truncateFile(const QString &path, qint64 size, QString *error);
/** 文件大小；不存在返回 -1 */
qint64 fileSize(const QString &path);

/** 磁盘空间预检；无法判定时返回 true（放行） */
bool checkDiskSpace(const QString &path, qint64 neededBytes, QString *error);

/** flush + 落盘（Windows FlushFileBuffers / POSIX fsync） */
bool syncFile(QFile &file, QString *error);

enum class CommitStatus { Ok, Exists, IoError };
/**
 * 将 .part 原子替换为最终文件：
 *   overwrite=true  ：覆盖已存在目标（POSIX rename / Windows MoveFileEx REPLACE_EXISTING）
 *   overwrite=false ：目标存在时失败（POSIX link 保证不覆盖）
 */
CommitStatus commitPart(const QString &partPath, const QString &finalPath, bool overwrite,
                        QString *error);

} // namespace FileService
