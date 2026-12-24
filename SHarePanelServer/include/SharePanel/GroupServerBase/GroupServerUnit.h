#pragma once

#include "SharePanel/GroupServerBase/GroupServerIdentity.h"

#include <QDateTime>
#include <QJsonObject>
#include <QString>

#include <atomic>
#include <cstdint>
#include <mutex>

namespace sc::groupserver {

// Common base for one logical group / room unit hosted by any of the three
// group server types. Identity, lifecycle state, error and statistics share
// the same shape across implementations, while start/stop and extras remain
// identity-specific.
class GroupServerUnit {
public:
    GroupServerUnit(GroupServerIdentity identity, std::uint32_t groupId,
                    QString name = {})
        : identity_(identity), groupId_(groupId), name_(std::move(name)) {}
    virtual ~GroupServerUnit() = default;

    GroupServerUnit(const GroupServerUnit&) = delete;
    GroupServerUnit& operator=(const GroupServerUnit&) = delete;

    // Default no-op lifecycle hooks; concrete identities may override these
    // or expose richer identity-specific start/stop signatures.
    virtual bool start() { return true; }
    virtual void stop() {}

    GroupServerIdentity identity() const noexcept { return identity_; }
    QString identityName() const { return sc::groupserver::identityName(identity_); }
    QString identityDisplayName() const {
        return sc::groupserver::identityDisplayName(identity_);
    }
    std::uint32_t groupId() const noexcept { return groupId_; }
    QString name() const { return name_; }
    bool ready() const noexcept { return ready_.load(); }

    virtual QJsonObject status() const {
        std::lock_guard<std::mutex> lock(mutex_);
        QJsonObject object;
        object.insert(QStringLiteral("identity"), identityName());
        object.insert(QStringLiteral("identityDisplayName"), identityDisplayName());
        object.insert(QStringLiteral("groupId"), static_cast<qint64>(groupId_));
        object.insert(QStringLiteral("name"), name_.isEmpty()
                                                  ? QStringLiteral("Group %1").arg(groupId_)
                                                  : name_);
        object.insert(QStringLiteral("ready"), ready_.load());
        object.insert(QStringLiteral("error"), error_);
        object.insert(QStringLiteral("startedAtUs"), static_cast<qint64>(startedAtUs_));
        object.insert(QStringLiteral("stats"), stats_);
        const QJsonObject extras = statusExtras();
        for (auto it = extras.constBegin(); it != extras.constEnd(); ++it) {
            object.insert(it.key(), it.value());
        }
        return object;
    }

protected:
    virtual QJsonObject statusExtras() const { return {}; }

    void setReady(bool value) noexcept { ready_.store(value); }
    void setError(const QString& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        error_ = error;
    }
    void markStarted() {
        std::lock_guard<std::mutex> lock(mutex_);
        error_.clear();
        startedAtUs_ = QDateTime::currentMSecsSinceEpoch() * 1000LL;
    }
    void setStats(const QJsonObject& stats) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_ = stats;
    }

private:
    GroupServerIdentity identity_;
    std::uint32_t groupId_;
    QString name_;
    std::atomic<bool> ready_{false};
    mutable std::mutex mutex_;
    QString error_;
    std::int64_t startedAtUs_ = 0;
    QJsonObject stats_;
};

} // namespace sc::groupserver
