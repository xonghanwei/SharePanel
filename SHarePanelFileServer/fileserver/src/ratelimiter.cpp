#include "ratelimiter.h"

#include <QMutexLocker>

namespace {

constexpr qint64 kMinCapacity = 64 * 1024;
constexpr qint64 kMaxWaitSliceMs = 1000;

} // namespace

RateLimiter::RateLimiter(qint64 bytesPerSecond)
    : m_rate(bytesPerSecond > 0 ? bytesPerSecond : 0)
{
    m_capacity = qMax<qint64>(kMinCapacity, m_rate);
    m_tokens = static_cast<double>(m_capacity);
    m_clock.start();
    m_lastNs = m_clock.nsecsElapsed();
}

qint64 RateLimiter::rate() const
{
    QMutexLocker locker(&m_mutex);
    return m_rate;
}

bool RateLimiter::enabled() const
{
    return rate() > 0;
}

void RateLimiter::refillLocked()
{
    const qint64 now = m_clock.nsecsElapsed();
    const qint64 deltaNs = now - m_lastNs;
    m_lastNs = now;
    if (deltaNs <= 0)
        return;

    m_tokens += static_cast<double>(deltaNs) * static_cast<double>(m_rate) / 1.0e9;
    if (m_tokens > static_cast<double>(m_capacity))
        m_tokens = static_cast<double>(m_capacity);
}

void RateLimiter::acquire(qint64 bytes)
{
    if (bytes <= 0)
        return;

    QMutexLocker locker(&m_mutex);
    if (m_rate <= 0)
        return;

    while (bytes > 0) {
        refillLocked();
        const qint64 want = qMin(bytes, m_capacity);
        if (m_tokens >= static_cast<double>(want)) {
            m_tokens -= static_cast<double>(want);
            bytes -= want;
            continue;
        }

        const double need = static_cast<double>(want) - m_tokens;
        qint64 waitMs = static_cast<qint64>(need * 1000.0 / static_cast<double>(m_rate)) + 1;
        if (waitMs < 1)
            waitMs = 1;
        if (waitMs > kMaxWaitSliceMs)
            waitMs = kMaxWaitSliceMs;
        m_wait.wait(&m_mutex, static_cast<unsigned long>(waitMs));
    }
}
