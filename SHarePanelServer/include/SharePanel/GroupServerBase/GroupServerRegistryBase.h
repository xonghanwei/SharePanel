#pragma once

#include "SharePanel/GroupServerBase/GroupServerIdentity.h"
#include "SharePanel/GroupServerBase/GroupServerUnit.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QVector>

#include <cstdint>

namespace sc::groupserver {

// Common base for the group / room registry of every group server identity.
// Ownership stays with the concrete registry; the base exposes identity-aware
// aggregate views used by the Web console and desktop UI.
class GroupServerRegistryBase {
public:
    explicit GroupServerRegistryBase(GroupServerIdentity identity,
                                     std::uint32_t maxGroups = 0)
        : identity_(identity), maxGroups_(maxGroups) {}
    virtual ~GroupServerRegistryBase() = default;

    GroupServerRegistryBase(const GroupServerRegistryBase&) = delete;
    GroupServerRegistryBase& operator=(const GroupServerRegistryBase&) = delete;

    virtual QString startAll() { return {}; }
    virtual void stopAll() {}

    GroupServerIdentity identity() const noexcept { return identity_; }
    QString identityName() const { return sc::groupserver::identityName(identity_); }
    QString identityDisplayName() const {
        return sc::groupserver::identityDisplayName(identity_);
    }
    std::uint32_t maxGroups() const noexcept { return maxGroups_; }
    void setMaxGroups(std::uint32_t value) noexcept { maxGroups_ = value; }
    std::size_t groupCount() const noexcept { return units_.size(); }

    std::size_t readyCount() const {
        std::size_t ready = 0;
        for (const GroupServerUnit* unit : units_) {
            if (unit && unit->ready()) ++ready;
        }
        return ready;
    }

    QJsonArray statuses() const {
        QJsonArray array;
        for (const GroupServerUnit* unit : units_) {
            if (unit) array.append(unit->status());
        }
        return array;
    }

    QJsonObject summary() const {
        QJsonObject object;
        object.insert(QStringLiteral("identity"), identityName());
        object.insert(QStringLiteral("identityDisplayName"), identityDisplayName());
        object.insert(QStringLiteral("groups"), static_cast<qint64>(groupCount()));
        object.insert(QStringLiteral("ready"), static_cast<qint64>(readyCount()));
        if (maxGroups_ > 0) {
            object.insert(QStringLiteral("maxGroups"), static_cast<qint64>(maxGroups_));
        }
        return object;
    }

protected:
    void addUnit(GroupServerUnit* unit) { units_.push_back(unit); }
    void clearUnits() { units_.clear(); }

private:
    GroupServerIdentity identity_;
    std::uint32_t maxGroups_;
    QVector<GroupServerUnit*> units_;
};

} // namespace sc::groupserver
