#pragma once

#include <QBitArray>
#include <QList>
#include <QString>
#include <QStringList>

#include "disttask.h"

class QFile;

/**
 * 接收节点骨架：分片落盘、位图去重、缺片区间、校验与原子提交。
 *
 * 文件生命周期：
 *   <store>/<path>.part  →（全部分片到齐 + SHA-256 通过）→ <store>/<path>
 * 校验失败时不覆盖既有目标文件，保证"要么旧版本、要么新版本"。
 */
class DistReceiver
{
public:
    struct Options {
        QString storeRoot;            ///< 接收根目录（相对路径的沙箱边界）
        bool keepPartOnFailure = true; ///< 校验失败时保留 .part 供排障
    };

    explicit DistReceiver(const Options &options);
    ~DistReceiver();

    DistReceiver(const DistReceiver &) = delete;
    DistReceiver &operator=(const DistReceiver &) = delete;

    /** 建 .part 与位图；若磁盘存在同任务的接收检查点（位图元数据）则恢复续收。
     *  路径越界/配额不足/无法创建时返回 false */
    bool begin(const DistManifest &manifest, QString *error);

    /** 处理一条分片报文：验 CRC/offset/长度，去重后按偏移写入 */
    bool onChunk(const QByteArray &packet, QString *error);

    bool hasHole() const;
    /** 单文件的缺片区间串，例如 "3-7,129"；无缺片返回空串 */
    QString rangesFor(int fid) const;
    /** 生成 NACK 负载：{"round":n,"missing":[{"fid":0,"ranges":"3-7"}]} */
    QString nackPayload(int round) const;

    /** 全部分片到齐 → SHA-256 校验 → 原子提交；失败时写 error */
    bool finish(QString *error);
    /** 中止并清理 .part（已提交的文件不受影响） */
    void cancel();

    /** 位图检查点落盘（R1）：每 32 片或静默 NACK 前调用，崩溃后可续收 */
    bool saveBitmap(QString *error);
    /** 删除接收检查点（提交成功或取消时） */
    void deleteMeta();
    /** 本次 begin 是否从磁盘检查点恢复（R1） */
    bool resumed() const { return m_resumed; }

    bool active() const { return m_active; }
    bool committed() const { return m_committed; }
    int received() const;
    int totalChunks() const;
    int duplicateDropped() const { return m_duplicates; }
    int corruptDropped() const { return m_corrupt; }
    const DistManifest &manifest() const { return m_manifest; }
    QStringList committedPaths() const { return m_committedPaths; }

private:
    struct Entry {
        DistFile file;
        QBitArray bitmap;
        int received = 0;
        QFile *part = nullptr;
        QString partPath;
        QString finalPath;
    };

    QString metaPathFor(const QString &taskId) const;
    Entry *entryFor(int fid);
    void closeParts();
    void cleanupParts();

    Options m_options;
    DistManifest m_manifest;
    QList<Entry> m_entries;
    bool m_active = false;
    bool m_committed = false;
    bool m_resumed = false;
    int m_duplicates = 0;
    int m_corrupt = 0;
    QStringList m_committedPaths;
};
