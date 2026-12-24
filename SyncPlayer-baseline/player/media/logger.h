#pragma once

#include <QString>

#include "syncplayer/log/Log.h"

// 播放器内核日志垫片：媒体内核只依赖这四个自由函数，
// 这里统一转发到三端共用的日志中心（LogManager）。
namespace syncplayer::media::detail {

inline QString compose(const QString& player, const QString& message)
{
    return player.isEmpty() ? message : QStringLiteral("[%1] %2").arg(player, message);
}

} // namespace syncplayer::media::detail

inline void spDebug(const QString& module, const QString& message,
                    const QString& player = QString())
{
    syncplayer::log::write(syncplayer::log::Level::Debug, module,
                           syncplayer::media::detail::compose(player, message));
}

inline void spInfo(const QString& module, const QString& message,
                   const QString& player = QString())
{
    syncplayer::log::write(syncplayer::log::Level::Info, module,
                           syncplayer::media::detail::compose(player, message));
}

inline void spWarn(const QString& module, const QString& message,
                   const QString& player = QString())
{
    syncplayer::log::write(syncplayer::log::Level::Warn, module,
                           syncplayer::media::detail::compose(player, message));
}

inline void spError(const QString& module, const QString& message,
                    const QString& player = QString())
{
    syncplayer::log::write(syncplayer::log::Level::Error, module,
                           syncplayer::media::detail::compose(player, message));
}
