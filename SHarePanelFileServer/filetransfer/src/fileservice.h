#pragma once

#include <QString>

namespace FileService {

/** 接收中的临时文件路径：<目标文件>.part */
QString partPathFor(const QString &path);

/** 分块读取计算 SHA-256（小写十六进制）；失败返回 false 并填充 error */
bool computeSha256(const QString &path, QString *hash, QString *error);

/**
 * 将请求路径解析为本机实际路径：
 *   allowAny=false（默认）：必须是 store-dir 内的相对路径，拒绝绝对路径与 ".." 越界；
 *   allowAny=true：按原样解析为绝对路径。
 */
bool resolveRemotePath(const QString &storeDir, const QString &requested, bool allowAny,
                       QString *resolved, QString *error);

bool ensureParentDir(const QString &path, QString *error);

bool removeIfExists(const QString &path, QString *error);

/** 文件大小；不存在返回 -1 */
qint64 fileSize(const QString &path);

} // namespace FileService
