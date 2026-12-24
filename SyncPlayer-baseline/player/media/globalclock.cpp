#include "globalclock.h"

GlobalClock& GlobalClock::instance()
{
    static GlobalClock inst;
    return inst;
}

GlobalClock::GlobalClock()
    : QObject(nullptr)
    , m_start(std::chrono::steady_clock::now())
    , m_pauseStarted(m_start)
{
    // 60fps 节拍 timer，给 FrameFan / MediaPlayer 订阅
    m_tickTimer = new QTimer(this);
    m_tickTimer->setTimerType(Qt::PreciseTimer);
    m_tickTimer->setInterval(16);
    connect(m_tickTimer, &QTimer::timeout, this, [this]() { emit tick(wallSeconds()); });
    m_tickTimer->start();
}

double GlobalClock::wallSeconds() const
{
    if (m_paused.load())
        return m_pauseAccumulated;

    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double>(now - m_start).count();
    return elapsed - m_pauseAccumulated;
}

qint64 GlobalClock::wallNs() const
{
    // wallSeconds 已经是秒，乘 1e9 得纳秒
    return qint64(wallSeconds() * 1e9);
}

void GlobalClock::setPaused(bool paused)
{
    if (m_paused.load() == paused)
        return;
    m_paused.store(paused);

    if (paused) {
        m_pauseStarted = std::chrono::steady_clock::now();
    } else {
        const auto now = std::chrono::steady_clock::now();
        const double delta = std::chrono::duration<double>(now - m_pauseStarted).count();
        m_pauseAccumulated += delta;
    }
    emit pausedChanged(paused);
}

void GlobalClock::reset()
{
    m_start = std::chrono::steady_clock::now();
    m_pauseAccumulated = 0.0;
    m_paused.store(false);
}
