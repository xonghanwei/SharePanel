#pragma once

#include "SharePanel/GroupServerBase/GroupServerLogBase.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <cstddef>
#include <cstdint>

namespace spgs::control {

using ManagementLogEntry = sc::groupserver::GroupServerLogEntry;

// Process-wide in-memory ring buffer shared by the web console and the Qt
// Widgets UI so both views show the same live operational log.
// Thin identity view over the common GroupServerLogBase.
class ManagementLog final : public sc::groupserver::GroupServerLogBase {
public:
    static ManagementLog& instance();
    static constexpr sc::groupserver::GroupServerIdentity kIdentity =
        sc::groupserver::GroupServerIdentity::AvManagement;

    void append(const QString& level, const QString& source,
                const QString& message);
    QJsonArray toJson(int limit = 200) const;
    void clear();
    std::size_t size() const;

    ManagementLog(const ManagementLog&) = delete;
    ManagementLog& operator=(const ManagementLog&) = delete;

private:
    ManagementLog()
        : sc::groupserver::GroupServerLogBase(kIdentity) {}
};

} // namespace spgs::control
