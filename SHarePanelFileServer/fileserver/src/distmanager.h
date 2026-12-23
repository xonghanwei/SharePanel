#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>

#include "distchunk.h"
#include "distreceiver.h"
#include "disttask.h"

class CloudLink;
class CloudMqttClient;
class QFile;

/**
 * MQTT 文件分发管理器（第 15 章 15.13 落地项 1~3）：
 *
 *   - 发起端：DistTask 状态机 + announce/chunk/control 发布 + progress/nack/ack 收集，
 *     发送窗口调度（每 tick 排空一个窗口名额，与客户端限流节奏一致）；
 *   - 接收端：DistReceiver 落盘 + announce 预检应答 + finish 栅栏 NACK + SHA-256 提交后 ack；
 *   - 网络：复用 CloudLink 的 CloudMqttClient，订阅 fsdist/v1/# 一个过滤器覆盖全部主题。
 *
 * 主题规范见文档 15.3：announce/control 用 QoS1，chunk/progress 用 QoS0，nack/ack 用 QoS1。
 */
class DistManager : public QObject
{
    Q_OBJECT

public:
    struct Options {
        QString storeRoot;                            ///< 源/接收共用根目录（路径沙箱边界）
        QString sn;                                   ///< 本节点 SN（主题中的 {sn} 段）
        int chunkSize = DistChunk::kDefaultChunkBytes;
        int maxPayloadBytes = 262144;                 ///< 256 KiB 单包上限（15.2）
        int mqttMaxFileBytes = 33554432;              ///< 32 MiB：MQTT 分发单文件上限（15.15-4）
        int windowSize = 32;                          ///< 发送窗口（15.9）
        int joinWindowMs = 3000;                      ///< 等待 ready 的窗口
        int settleWindowMs = 5000;                    ///< finish 后等待 nack/ack 的窗口
        int collectWindowMs = 10000;                  ///< 收集 ack 的窗口
        int pumpIntervalMs = 20;                      ///< 发送泵 tick
    };

    DistManager(const Options &options, CloudLink *link, QObject *parent = nullptr);
    ~DistManager() override;

    /** 发起分发（主线程入口）；成功后 taskId 有效。
     *  任一文件超过 mqttMaxFileBytes 时自动改走云端暂存（targets 可指定 SN 列表或 ["*"]） */
    bool start(const QStringList &relativePaths, const QStringList &targets, QString *taskId,
               QString *error);
    /** 取消当前发起任务；taskId 为空表示取消当前任务（暂存分流任务不支持取消） */
    bool cancel(const QString &taskId, QString *error);

    /** HTTP 工作线程入口：阻塞投递到主线程执行 */
    bool startThreadSafe(const QStringList &relativePaths, const QStringList &targets,
                         QString *taskId, QString *error);
    bool cancelThreadSafe(const QString &taskId, QString *error);

    /** 线程安全的状态快照（脱敏：不含任何地址与凭据） */
    QJsonObject statusJson() const;

    /** 暂存上传任务完成回调（由线程池上传任务通过 QMetaObject 投递回主线程） */
    void onSpoolUploadDone(const QString &sn, const QString &path, bool ok,
                           const QString &objectId, const QString &error);

signals:
    void changed();

private:
    void bindMqtt();
    void onMessage(const QString &topic, const QByteArray &payload);
    void onMqttReconnected();
    // 发起端
    void handleAnnounce(const QString &taskId, const QJsonObject &payload);
    void handleProgress(const QString &taskId, const QString &sn, const QJsonObject &payload);
    void handleNack(const QString &taskId, const QJsonObject &payload);
    void handleAck(const QString &taskId, const QString &sn, const QJsonObject &payload);
    int resendMissingRanges(const QString &taskId, const QJsonArray &entries, bool fromRecovery);
    void republishAnnounce(const QString &taskId);
    void republishFinish(const QString &taskId);
    bool publishJson(const QString &topic, const QJsonObject &payload, int qos, QString *error);
    // 断点续跑（15.15-3）：检查点落盘与恢复调度
    QString checkpointPath() const;
    void saveCheckpoint();
    void dropCheckpoint();
    void tryResumeCheckpoint();
    // 大文件分流（15.15-4）：超过 MQTT 单文件上限的任务改走云端暂存
    QStringList resolveSpoolTargets(const QStringList &targets) const;
    bool startSpoolRoute(const QStringList &relativePaths, const QStringList &targets,
                         QString *taskId, QString *error);
    /** 重新提交一次暂存上传（失败自动重推，R3） */
    void retrySpoolUpload(const QString &sn, const QString &path);
    /** 提交单个暂存上传任务到线程池 */
    void submitSpoolUpload(const QString &sn, const QString &path);
    // 静默 NACK（15.15-2）
    void onSilenceTimeout();
    void buildSendPlan();
    void pump();
    void onPhaseTimeout();
    void beginSettle();
    void beginCollect();
    void finalizeSender();
    void teardownSender(const QString &reason);
    // 接收端
    void handleReceiverChunk(const QByteArray &payload);
    void finishReceiver();
    void teardownReceiver();
    QJsonArray missingArrayOfReceiver() const;
    void refreshSnapshot();

    Options m_options;
    CloudLink *m_link = nullptr;
    CloudMqttClient *m_mqtt = nullptr;
    bool m_filterSubscribed = false;

    // 发起端状态（仅主线程访问）
    DistTask m_task;
    QList<QPair<int, quint32>> m_sendPlan; ///< 全部 (fid, index)，按文件顺序展开
    int m_planCursor = 0;
    QHash<int, QFile *> m_sources;         ///< fid -> 已打开的源文件
    QTimer *m_pump = nullptr;
    QTimer *m_phase = nullptr;             ///< join / settle / collect 单次定时
    QHash<QString, QString> m_acks;        ///< sn -> success/failed/skipped
    QSet<QString> m_joinedSns;             ///< 已计入 ready/skipped 的节点，防重播重复计数
    QSet<QString> m_skippedSns;            ///< skipped 的节点集合（summary 用）
    QString m_activeTaskId;
    int m_recentSent = 0;                  ///< 自适应窗口评估样本：最近发送数（R2）
    int m_recentNacked = 0;                ///< 自适应窗口评估样本：最近补发数（R2）
    int m_announceRetries = 0;             ///< announce 重播次数（15.5：最多 3 次）
    int m_announceReplays = 0;             ///< 累计重播次数（超时重播 + replay 响应）
    int m_recoveryResends = 0;             ///< receiving 重报触发的补发片数
    int m_nackResends = 0;                 ///< NACK 触发的补发片数
    int m_reReports = 0;                   ///< 接收端断线重连后的位图重报次数
    int m_recvResumed = 0;                 ///< 跨任务累计：接收端磁盘检查点恢复次数（R1）
    int m_resumed = false;                ///< 本次进程恢复了落盘任务（15.15-3）
    int m_resumedTotal = 0;               ///< 跨任务累计：检查点恢复次数（运维观测）

    QTimer *m_silence = nullptr;           ///< 接收端静默 NACK 定时（15.15-2）
    qint64 m_lastChunkMs = 0;              ///< 最后一次收到分片的时刻
    int m_silentNacks = 0;                 ///< 静默期主动 NACK 计数

    // 大文件分流（15.15-4）：云端暂存路径
    QHash<QString, qint64> m_onlineSns;    ///< sn -> 最近一次状态心跳时刻（在线集合）
    bool m_spoolActive = false;
    QString m_spoolTaskId;
    QList<DistFile> m_spoolFiles;
    QStringList m_spoolTargets;
    struct SpoolItemState {
        QString state = QStringLiteral("queued"); ///< queued/running/done/failed/retrying/canceled
        QString objectId;
        QString error;
        int attempts = 0;                        ///< 上传尝试次数（自动重推 ≤2 次）
    };
    QHash<QString, SpoolItemState> m_spoolStates; ///< key = sn + "\n" + 相对路径
    bool m_spoolCanceled = false;                 ///< 分流任务已被逻辑取消（R3）

    // 接收端状态（仅主线程访问）
    DistReceiver *m_receiver = nullptr;
    QString m_receiverTaskId;
    int m_ignoredChunks = 0;

    mutable QMutex m_mutex;
    QJsonObject m_statusCache;             ///< 受 m_mutex 保护（Web 线程读）
};
