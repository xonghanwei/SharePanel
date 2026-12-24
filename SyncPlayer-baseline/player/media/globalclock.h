#pragma once

#include <QObject>
#include <QTimer>
#include <atomic>
#include <chrono>

// 全局主时钟：所有 MediaPlayer 从这里取墙钟时间戳，保证多 tile（多副屏）呈现对齐。
//
// 设计原则：
//   - 单例，进程内唯一；用 QElapsedTimer（底层是 QueryPerformanceCounter）
//   - 提供 setPaused(bool) 支持全局暂停；每个 MediaPlayer 自己维护相对 offset
//   - 分辨率：QElapsedTimer 精度 ≈ 100ns（Windows QPC）；1ms 节拍足够 60fps 对齐
//   - MediaPlayer 仍独立有自己的 m_rate / m_clockBase，masterClock() = globalClock() - offset
//
// 使用：
//   double now = GlobalClock::instance().wallSeconds();  // 墙钟（秒）
class GlobalClock : public QObject
{
    Q_OBJECT
public:
    static GlobalClock& instance();

    // 墙钟秒数（单调递增，暂停时冻结）
    double wallSeconds() const;
    qint64 wallNs() const;

    bool isPaused() const { return m_paused.load(); }

    // 全局暂停/恢复：所有 MediaPlayer 应联动
    void setPaused(bool paused);

    // 重置（切 session / 重启播放时）
    void reset();

signals:
    void tick(double wallSeconds);       // 60fps 节拍，供 FrameFan 等订阅
    void pausedChanged(bool paused);

private:
    GlobalClock();

    std::chrono::steady_clock::time_point m_start;
    mutable std::atomic<bool> m_paused{false};
    double m_pauseAccumulated = 0.0;  // 累积暂停时长（秒）
    std::chrono::steady_clock::time_point m_pauseStarted;

    QTimer* m_tickTimer = nullptr;
};
