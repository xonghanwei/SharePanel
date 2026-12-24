#include "syncplayer/player/media/PlaybackClock.h"

namespace syncplayer::player {

PlaybackClock::PlaybackClock(IWallClock& wallClock)
    : m_wallClock(wallClock)
{
}

double PlaybackClock::wallSeconds() const
{
    return m_wallClock.nowSeconds();
}

void PlaybackClock::start(double positionSeconds)
{
    m_base = wallSeconds() - positionSeconds / m_rate;
    m_running = true;
}

void PlaybackClock::pause(double positionSeconds)
{
    m_base = positionSeconds;
    m_running = false;
}

void PlaybackClock::stop()
{
    m_base = 0.0;
    m_running = false;
}

void PlaybackClock::seek(double positionSeconds)
{
    if (m_running)
        m_base = wallSeconds() - positionSeconds / m_rate;
    else
        m_base = positionSeconds;
}

void PlaybackClock::nudge(double deltaSeconds)
{
    m_base -= deltaSeconds / m_rate;
}

double PlaybackClock::setRate(double rate)
{
    const double current = positionSeconds();
    m_rate = rate;
    if (m_running)
        m_base = wallSeconds() - current / m_rate;
    return current;
}

double PlaybackClock::positionSeconds() const
{
    if (m_running)
        return (wallSeconds() - m_base) * m_rate;
    return m_base;
}

double PlaybackClock::rate() const
{
    return m_rate;
}

bool PlaybackClock::isRunning() const
{
    return m_running;
}

} // namespace syncplayer::player
