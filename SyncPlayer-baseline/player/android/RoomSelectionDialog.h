#pragma once

#include <QDialog>

#include "syncplayer/protocol/WireTypes.h"

class QCheckBox;
class QSpinBox;

namespace syncplayer::player {

// Android 启动时的房间选择界面：0 表示自动加入空闲房间。
class RoomSelectionDialog final : public QDialog {
    Q_OBJECT

public:
    RoomSelectionDialog(protocol::RoomId initialRoom, bool initialHost,
                        QWidget* parent = nullptr);

    protocol::RoomId selectedRoom() const;
    // 勾选“作为主播进入”返回 true，不勾选为分播。
    bool selectedHost() const;

private:
    QSpinBox* roomSpin_ = nullptr;
    QCheckBox* hostCheck_ = nullptr;
};

} // namespace syncplayer::player
