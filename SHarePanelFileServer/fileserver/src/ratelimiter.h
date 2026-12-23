#pragma once

#include <QElapsedTimer>
#include <QMutex>
#include <QString>
#include <QWaitCondition>

/** 单条目录限速规则（P21）：relPath 相对同步根，"." 表示同步根 */
struct DirRateRule {
    QString relPath;
    qint64 rate = 0;
};

/**
 * 令牌桶限速器（线程安全）。
 *
 *   rate <= 0 ：不限速，acquire() 立即返回（P1~P8 行为不变）；
 *   rate > 0  ：桶容量取 1 秒额度（下限 64 KiB），请求超过容量时分段等待。
 *
 * 同一实例可被全部入站会话与出站任务共享，形成进程级全局带宽上限。
 */
class RateLimiter
{
public:
    explicit RateLimiter(qint64 bytesPerSecond);

    qint64 rate() const;
    bool enabled() const;

    /** 申请 bytes 字节的收发额度；额度不足时阻塞等待。 */
    void acquire(qint64 bytes);

private:
    void refillLocked();

    mutable QMutex m_mutex;
    QWaitCondition m_wait;
    qint64 m_rate = 0;
    qint64 m_capacity = 0;
    double m_tokens = 0.0;
    qint64 m_lastNs = 0;
    QElapsedTimer m_clock;
};
