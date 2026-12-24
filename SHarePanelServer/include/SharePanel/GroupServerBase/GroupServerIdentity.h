#pragma once

#include <QString>

#include <cstdint>

namespace sc::groupserver {

// The upper server hosts three distinct types of group servers. They share
// this common base (identity, lifecycle, log, registry, management Web/UI),
// but each type has its own process, identity and business implementation.
// They must never be merged into a single server type.
enum class GroupServerIdentity : std::uint32_t {
    GatewayManagement = 1, // 网关管理平台（分组服务器）
    Group = 2,             // 分组服务器
    AvManagement = 3,      // 音视频管理平台（分组服务器）
};

inline QString identityName(GroupServerIdentity identity) {
    switch (identity) {
    case GroupServerIdentity::GatewayManagement:
        return QStringLiteral("gateway-management");
    case GroupServerIdentity::Group:
        return QStringLiteral("group");
    case GroupServerIdentity::AvManagement:
        return QStringLiteral("av-management");
    }
    return QStringLiteral("unknown");
}

inline QString identityDisplayName(GroupServerIdentity identity) {
    switch (identity) {
    case GroupServerIdentity::GatewayManagement:
        return QStringLiteral("网关管理平台（分组服务器）");
    case GroupServerIdentity::Group:
        return QStringLiteral("分组服务器");
    case GroupServerIdentity::AvManagement:
        return QStringLiteral("音视频管理平台（分组服务器）");
    }
    return QStringLiteral("未知分组服务器");
}

inline GroupServerIdentity parseGroupServerIdentity(const QString& value) {
    const QString normalized = value.trimmed().toLower();
    if (normalized == QLatin1String("gateway-management") ||
        normalized == QLatin1String("gateway_management") ||
        normalized == QLatin1String("gateway")) {
        return GroupServerIdentity::GatewayManagement;
    }
    if (normalized == QLatin1String("av-management") ||
        normalized == QLatin1String("av_management") ||
        normalized == QLatin1String("av")) {
        return GroupServerIdentity::AvManagement;
    }
    return GroupServerIdentity::Group;
}

inline std::uint32_t identityCode(GroupServerIdentity identity) {
    return static_cast<std::uint32_t>(identity);
}

} // namespace sc::groupserver
