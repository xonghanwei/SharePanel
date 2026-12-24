#pragma once

#include <QHash>
#include <QVector>
#include <QWidget>

#include "syncplayer/player/RoomDiscoveryWatcher.h"

class QHBoxLayout;
class QPushButton;

namespace syncplayer::player {

// 标题栏正中的房间标签条：每个房间一个标签，显示分播数量；
// 空闲房间可点击切换，房间有人时高亮且不可切换。
class RoomTabsBar final : public QWidget {
    Q_OBJECT

public:
    explicit RoomTabsBar(QWidget* parent = nullptr);

    void setRoomCount(int count);
    void setRooms(const QVector<RoomStatus>& rooms);
    void setCurrentRoom(quint32 roomId);
    // 播放未结束时禁用其他房间标签，hover 给出原因。
    void setSwitchEnabled(bool enabled, const QString& reason);

signals:
    void roomActivated(quint32 roomId);

private:
    void ensureTab(quint32 roomId);
    void refreshTab(quint32 roomId);

    QHBoxLayout* layout_ = nullptr;
    QHash<quint32, QPushButton*> tabs_;
    QHash<quint32, RoomStatus> status_;
    quint32 currentRoom_ = 0;
    bool switchEnabled_ = true;
    QString switchDisabledReason_;
};

} // namespace syncplayer::player
