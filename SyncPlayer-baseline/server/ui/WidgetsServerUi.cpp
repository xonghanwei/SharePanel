#include "WidgetsServerUi.h"

#include "ServerWindow.h"

namespace syncplayer::serverui {

WidgetsServerUi::WidgetsServerUi(IServerUiHost& host)
    : host_(host)
{
}

WidgetsServerUi::~WidgetsServerUi() = default;

void WidgetsServerUi::show()
{
    if (window_ == nullptr) {
        window_ = std::make_unique<ServerWindow>(host_);
    }
    window_->show();
    window_->raise();
    window_->activateWindow();
}

void WidgetsServerUi::stop()
{
    window_.reset();
}

} // namespace syncplayer::serverui
