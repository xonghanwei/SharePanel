#include "ServerUi.h"

#include "WidgetsServerUi.h"

#include "syncplayer/log/Log.h"

namespace syncplayer::serverui {
namespace {

// 无 UI：只跑服务器核心。没有窗口，进程由事件循环保持运行。
class HeadlessServerUi final : public IServerUi {
public:
    void show() override
    {
        log::write(log::Level::Info, QStringLiteral("Server"),
                   QStringLiteral("UI: headless（无界面，仅运行服务器核心）"));
    }
    void stop() override {}
};

// QML 骨架：接口已就位，QML 引擎与页面尚未接入。
class QmlServerUi final : public IServerUi {
public:
    void show() override
    {
        log::write(log::Level::Warn, QStringLiteral("Server"),
                   QStringLiteral("UI: qml 为骨架实现，尚未接入 QML 页面"));
    }
    void stop() override {}
};

// Web 骨架：HTTP 承载由服务器核心统一装配（ui/httpPort），网页与前端命令接口尚未接入。
class WebServerUi final : public IServerUi {
public:
    void show() override
    {
        log::write(log::Level::Warn, QStringLiteral("Server"),
                   QStringLiteral("UI: web 为骨架实现，HTTP 已由服务器核心承载，"
                                  "前端页面与命令接口待接入"));
    }
    void stop() override {}
};

} // namespace

std::unique_ptr<IServerUi> createServerUi(UiKind kind, IServerUiHost& host)
{
    switch (kind) {
    case UiKind::Headless:
        return std::make_unique<HeadlessServerUi>();
    case UiKind::Widgets:
        return std::make_unique<WidgetsServerUi>(host);
    case UiKind::Qml:
        return std::make_unique<QmlServerUi>();
    case UiKind::Web:
        return std::make_unique<WebServerUi>();
    }
    return nullptr;
}

} // namespace syncplayer::serverui
