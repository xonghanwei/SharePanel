#include "control/ManagementLog.h"

#include "syncplayer/transport/MonoClock.h"

namespace spgs::control {

ManagementLog& ManagementLog::instance()
{
    static ManagementLog log;
    return log;
}

void ManagementLog::append(const QString& level, const QString& source,
                           const QString& message)
{
    if (message.isEmpty()) {
        return;
    }
    sc::groupserver::GroupServerLogBase::forIdentity(kIdentity).append(
        level, source, message,
        static_cast<std::int64_t>(syncplayer::transport::steadyNowMonoUs()));
}

QJsonArray ManagementLog::toJson(int limit) const
{
    return sc::groupserver::GroupServerLogBase::forIdentity(kIdentity).toJson(limit);
}

void ManagementLog::clear()
{
    sc::groupserver::GroupServerLogBase::forIdentity(kIdentity).clear();
}

std::size_t ManagementLog::size() const
{
    return sc::groupserver::GroupServerLogBase::forIdentity(kIdentity).size();
}

} // namespace spgs::control
