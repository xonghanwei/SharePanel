#pragma once

#include "SharePanel/GroupServerBase/GroupServerIdentity.h"
#include "SharePanel/Logging/LogForwarder.h"
#include "SharePanel/Logging/UnifiedLog.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>

namespace sc::groupserver {

struct GroupServerLogEntry {
    std::int64_t timestampUs = 0;
    QString time;
    QString level;
    QString source;
    QString message;
    QString server;
    QString event;
    QString timestamp;

    QJsonObject toJson() const {
        QJsonObject object = sc::logging::makeUnifiedLog(
            server, event.isEmpty() ? QStringLiteral("log") : event, level, message,
            source, timestamp.isEmpty() ? sc::logging::unifiedLogTimestamp() : timestamp);
        object.insert(QStringLiteral("timestampUs"), static_cast<qint64>(timestampUs));
        object.insert(QStringLiteral("time"), time);
        object.insert(QStringLiteral("level"), level);
        object.insert(QStringLiteral("source"), source);
        return object;
    }
};

// Shared process-wide ring buffer for all three group server identities.
// Each identity owns an isolated buffer so Web and desktop UI of a given
// management platform always show the same live operational log.
class GroupServerLogBase {
public:
    explicit GroupServerLogBase(GroupServerIdentity identity)
        : identity_(identity) {}
    virtual ~GroupServerLogBase() = default;

    static GroupServerLogBase& forIdentity(GroupServerIdentity identity) {
        static const std::array<std::unique_ptr<GroupServerLogBase>, 3> logs = {
            std::make_unique<GroupServerLogBase>(GroupServerIdentity::GatewayManagement),
            std::make_unique<GroupServerLogBase>(GroupServerIdentity::Group),
            std::make_unique<GroupServerLogBase>(GroupServerIdentity::AvManagement),
        };
        const std::size_t index = identityCode(identity) - 1;
        return *logs.at(index < logs.size() ? index : 0);
    }

    GroupServerIdentity identity() const noexcept { return identity_; }
    QString identityName() const { return sc::groupserver::identityName(identity_); }

    void append(const QString& level, const QString& source, const QString& message,
                std::int64_t timestampUs = 0) {
        GroupServerLogEntry entry;
        entry.timestampUs = timestampUs != 0
                                ? timestampUs
                                : QDateTime::currentMSecsSinceEpoch() * 1000LL;
        entry.time = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss.zzz"));
        entry.level = level;
        entry.source = source;
        entry.message = message;
        entry.server = identityDisplayName(identity_);
        entry.event = source.isEmpty() ? QStringLiteral("log") : source;
        entry.timestamp = sc::logging::unifiedLogTimestamp();
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.push_back(std::move(entry));
        while (entries_.size() > capacity_) {
            entries_.pop_front();
        }
        sc::logging::LogForwarder::enqueue(entry.toJson());
    }

    QJsonArray toJson(int limit = 200) const {
        std::lock_guard<std::mutex> lock(mutex_);
        QJsonArray array;
        if (limit <= 0) return array;
        const std::size_t count = std::min(entries_.size(), static_cast<std::size_t>(limit));
        auto it = entries_.end() - static_cast<std::ptrdiff_t>(count);
        for (; it != entries_.end(); ++it) {
            array.append(it->toJson());
        }
        return array;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.clear();
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

private:
    GroupServerIdentity identity_;
    mutable std::mutex mutex_;
    std::deque<GroupServerLogEntry> entries_;
    std::size_t capacity_ = 1000;
};

} // namespace sc::groupserver
