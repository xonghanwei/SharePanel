#pragma once

#include <QAtomicInteger>
#include <QJsonObject>
#include <QMutex>
#include <QThread>

class Discovery;
class NodeConfig;

/**
 * 种子节点自动维护（独立线程，不阻塞 HTTP 与文件传输）：
 *
 *   - 周期性检查配置里的种子节点，按地址匹配已发现终端的心跳与时间戳；
 *   - 某个种子超过阈值没有心跳时，从「在线、非种子、非本机」的终端里挑接替者，
 *     严格按「加入集群时间」升序、同时间再比进程启动时间与 SN，最早加入者优先；
 *   - 接替候选在落盘前的探测中不可用时，自动顺延到排序里的下一个；
 *   - 替换是原子操作：先以单调递增的 seedVersion 原子落盘（QSaveFile），成功后再
 *     更新发现层并向所有在线节点广播 /api/seeds/sync；版本号 + 确定性仲裁保证
 *     多节点并发替换也不会出现种子列表分裂；
 *   - 全过程写入日志（节点标识、时间戳、接替顺序、同步结果），便于事后追溯。
 */
class SeedMaintainer : public QThread
{
    Q_OBJECT

public:
    SeedMaintainer(NodeConfig *node, Discovery *discovery, int intervalMs = 10000,
                   QObject *parent = nullptr);
    ~SeedMaintainer() override;

    void stop();

    /**
     * 立即执行一次检查并返回摘要（直接作为 /api/seeds/auto 的响应体）。
     * force=true 时使用更短的离线判定（默认 8 秒），但仍要求种子确实没有心跳。
     */
    QJsonObject evaluateOnce(bool force, int offlineSecs);

protected:
    void run() override;

private:
    QJsonObject evaluate(bool force, int offlineSecs);

    NodeConfig *m_node;
    Discovery *m_discovery;
    const int m_intervalMs;
    /** 定时检查与网页手动触发互斥，保证同一时刻只有一次替换在进行 */
    QMutex m_evalMutex;
    QAtomicInteger<int> m_stop{0};
};
