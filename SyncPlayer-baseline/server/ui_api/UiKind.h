#pragma once

#include <QString>

namespace syncplayer::serverui {

// UI 实现种类：服务器根对象按配置只选一种创建，同一时刻只有一种生效。
enum class UiKind {
    Headless, // 无 UI，仅运行服务器核心
    Widgets,  // Qt Widgets（ServerWindow）
    Qml,      // QML（骨架）
    Web,      // HTTP 服务 + 前端页面（骨架）
};

inline const char* uiKindName(UiKind kind)
{
    switch (kind) {
    case UiKind::Headless:
        return "headless";
    case UiKind::Widgets:
        return "widgets";
    case UiKind::Qml:
        return "qml";
    case UiKind::Web:
        return "web";
    }
    return "unknown";
}

// 文本解析：无法识别时返回 false，由调用方决定回退策略。
inline bool parseUiKind(const QString& text, UiKind& kind)
{
    const QString value = text.trimmed().toLower();
    if (value.isEmpty()) {
        return false;
    }
    if (value == QStringLiteral("headless") || value == QStringLiteral("none")
        || value == QStringLiteral("off") || value == QStringLiteral("console")) {
        kind = UiKind::Headless;
        return true;
    }
    if (value == QStringLiteral("widgets") || value == QStringLiteral("widget")
        || value == QStringLiteral("qt") || value == QStringLiteral("desktop")) {
        kind = UiKind::Widgets;
        return true;
    }
    if (value == QStringLiteral("qml") || value == QStringLiteral("quick")) {
        kind = UiKind::Qml;
        return true;
    }
    if (value == QStringLiteral("web") || value == QStringLiteral("http")
        || value == QStringLiteral("browser")) {
        kind = UiKind::Web;
        return true;
    }
    return false;
}

} // namespace syncplayer::serverui
