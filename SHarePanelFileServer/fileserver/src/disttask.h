#pragma once

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

/** 清单中的单个文件 */
struct DistFile {
    int fid = 0;
    QString path;   ///< 相对 store 根目录的路径（已规范化）
    qint64 size = 0;
    QString sha256; ///< 全文件哈希（小写十六进制）
    int chunks = 0;
};

/** 分发清单（announce 主题负载） */
struct DistManifest {
    QString taskId;
    int version = 1;
    QString source;  ///< 发起节点 SN
    qint64 createdAt = 0;
    int chunkSize = 0;
    int ttlSecs = 86400;
    QList<DistFile> files;
    QStringList targets; ///< 目标 SN 列表，"*" 表示集群内全部在线节点

    QJsonObject toJson() const;
    static bool fromJson(const QJsonObject &object, DistManifest *manifest, QString *error);
    bool validate(QString *error) const;
};

/** 发起节点的任务状态（与设计文档 4.1 一致） */
enum class DistState {
    Idle,
    Prepare,
    Announce,
    WaitJoin,
    Streaming,
    Settle,
    Repair,
    Collect,
    Done,
    Partial,
    Failed,
    Canceled
};

QString distStateName(DistState state);
bool distStateFromName(const QString &name, DistState *state);
bool distTransitionAllowed(DistState from, DistState to);
bool distStateTerminal(DistState state);

/** 路径沙箱：只接受 store 根目录内的相对路径（拒绝绝对路径、盘符、.. 越界） */
bool distRelativePathSafe(const QString &path, QString *error);

/**
 * 发起节点任务骨架：
 *   - 生成清单（SHA-256、分片数、单包上限校验）；
 *   - 状态机流转与合法性校验；
 *   - 发送进度与重传轮次计量；
 *   - task.json 的序列化/反序列化与落盘，用于断点恢复。
 *
 * 网络发送（announce/chunk/control）由上层调用 CloudMqttClient 完成，
 * 本类只负责"发什么、发到哪一步"的业务状态。
 */
class DistTask
{
public:
    DistTask() = default;

    /**
     * 构建清单并进入 Prepare 状态。
     * @param taskId         全局唯一任务号（32 位十六进制）
     * @param source         发起节点 SN
     * @param relativePaths  相对 storeRoot 的文件路径列表
     * @param storeRoot      源文件根目录
     * @param chunkSize      分片数据大小；<=0 使用默认 128 KiB
     * @param maxPayloadBytes 单包上限；>0 时校验分片 + 报文头不超限
     */
    bool prepare(const QString &taskId, const QString &source, const QStringList &relativePaths,
                 const QString &storeRoot, int chunkSize, int maxPayloadBytes, QString *error);

    DistState state() const { return m_state; }
    const DistManifest &manifest() const { return m_manifest; }
    QString lastError() const { return m_lastError; }

    /** 状态流转；非法流转返回 false 并写 error */
    bool transition(DistState next, QString *error);

    /** 加入阶段统计：expected=目标数，ready=已就绪，skipped=已存在同内容免传 */
    void onJoin(int expected, int ready, int skipped);
    /** 分片发送计量（重复调用同一分片只计一次） */
    void onChunkSent(int fid, quint32 index);
    /** 收到 NACK：累计缺失请求数与重传轮次 */
    void onNack(int missingChunks);
    void bumpRetryRound() { ++m_retryRounds; }

    /** 发送窗口（15.9）：窗口内未排空的分片上限，默认 32 片 */
    void setWindowSize(int chunks);
    /** 覆盖清单目标列表（分流路由在 prepare 后按需写入） */
    void setTargets(const QStringList &targets) { m_manifest.targets = targets; }
    int windowSize() const { return m_windowSize; }
    int inflight() const { return m_inflight; }
    bool windowHasRoom() const { return m_inflight < m_windowSize; }
    /** 一片已排空（发送完成或被丢弃），释放窗口名额 */
    void onChunkDrained();

    /**
     * 发送窗口自适应（R2）：按最近样本的 NACK 率调整。
     *  - rate > 5%：窗口减半（下限 kMinAutoWindow = 8）；
     *  - 零 NACK 且窗口低于本任务上限：翻倍恢复；
     *  - 样本不足以判断（total < 8）时不动。
     */
    void adjustWindow(int sent, int nacked);
    int maxWindow() const { return m_maxWindow; }

    /** 重传退避（15.5）：2 s → 4 s → 8 s，轮次用尽后保持 8 s */
    int retryDelayMs() const;
    bool canRetry() const { return m_retryRounds < kMaxRetryRounds; }

    int expectedNodes() const { return m_expected; }
    int readyNodes() const { return m_ready; }
    int skippedNodes() const { return m_skipped; }
    int sentChunks() const { return m_sentChunks; }
    int nackedChunks() const { return m_nackedChunks; }
    int retryRounds() const { return m_retryRounds; }
    int totalChunks() const;

    QJsonObject toJson() const;
    bool fromJson(const QJsonObject &object, QString *error);
    bool save(const QString &path, QString *error) const;
    bool load(const QString &path, QString *error);

private:
    static constexpr int kMaxRetryRounds = 3;
    static constexpr int kMinAutoWindow = 8; ///< 窗口自适应下限（R2）

    DistManifest m_manifest;
    DistState m_state = DistState::Idle;
    int m_expected = 0;
    int m_ready = 0;
    int m_skipped = 0;
    int m_sentChunks = 0;
    int m_nackedChunks = 0;
    int m_retryRounds = 0;
    int m_windowSize = 32;
    int m_inflight = 0;
    int m_maxWindow = 0;     ///< 本任务的窗口上限（首次 setWindowSize 记录，自适应不超过）
    QSet<qint64> m_sentKeys; ///< (fid << 32) | index，用于幂等计量
    QString m_lastError;
};
