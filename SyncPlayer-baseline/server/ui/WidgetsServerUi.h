#pragma once

#include <memory>

#include "ServerUi.h"

namespace syncplayer::serverui {

class ServerWindow;

// Qt Widgets 实现：把现有 ServerWindow 包成 IServerUi。
// 只持有窗口（视图）与宿主接口引用，不接触任何业务对象。
class WidgetsServerUi final : public IServerUi {
public:
    explicit WidgetsServerUi(IServerUiHost& host);
    ~WidgetsServerUi() override;

    void show() override;
    void stop() override;

private:
    IServerUiHost& host_;
    std::unique_ptr<ServerWindow> window_;
};

} // namespace syncplayer::serverui
