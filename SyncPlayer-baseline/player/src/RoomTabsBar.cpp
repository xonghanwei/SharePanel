#include "syncplayer/player/RoomTabsBar.h"

#include <QHBoxLayout>
#include <QPushButton>
#include <QStyle>
#include <QVariant>

namespace syncplayer::player {
namespace {

constexpr int kDefaultRoomCount = 0;

} // namespace

RoomTabsBar::RoomTabsBar(QWidget* parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("RoomTabs"));
    setMouseTracking(true);   // 禁用标签的悬停提示依赖容器收到 MouseMove
    layout_ = new QHBoxLayout(this);
    layout_->setContentsMargins(0, 0, 0, 0);
    layout_->setSpacing(3);
    setRoomCount(kDefaultRoomCount);
}

void RoomTabsBar::setRoomCount(int count)
{
    // 配置变小（如 2 房）时移除多余标签，避免残留初始 4 个。
    for (auto it = tabs_.begin(); it != tabs_.end();) {
        if (static_cast<int>(it.key()) > count) {
            QPushButton* button = it.value();
            layout_->removeWidget(button);
            button->deleteLater();
            it = tabs_.erase(it);
        } else {
            ++it;
        }
    }
    for (int roomId = 1; roomId <= count; ++roomId) {
        ensureTab(static_cast<quint32>(roomId));
    }
}

void RoomTabsBar::setRooms(const QVector<RoomStatus>& rooms)
{
    status_.clear();
    for (const RoomStatus& room : rooms) {
        if (room.roomId == 0) {
            continue;
        }
        status_.insert(room.roomId, room);
        // 服务端存在超出默认数量的房间时也补出标签。
        ensureTab(room.roomId);
    }
    for (auto it = tabs_.cbegin(); it != tabs_.cend(); ++it) {
        refreshTab(it.key());
    }
}

void RoomTabsBar::setCurrentRoom(quint32 roomId)
{
    if (currentRoom_ == roomId) {
        return;
    }
    const quint32 previous = currentRoom_;
    currentRoom_ = roomId;
    if (previous != 0 && tabs_.contains(previous)) {
        refreshTab(previous);
    }
    if (roomId != 0) {
        if (!tabs_.contains(roomId)) {
            ensureTab(roomId);
        }
        refreshTab(roomId);
    }
}

void RoomTabsBar::setSwitchEnabled(bool enabled, const QString& reason)
{
    if (switchEnabled_ == enabled && switchDisabledReason_ == reason) {
        return;
    }
    switchEnabled_ = enabled;
    switchDisabledReason_ = reason;
    for (auto it = tabs_.cbegin(); it != tabs_.cend(); ++it) {
        refreshTab(it.key());
    }
}

void RoomTabsBar::ensureTab(quint32 roomId)
{
    if (tabs_.contains(roomId)) {
        return;
    }
    auto* button = new QPushButton(this);
    button->setObjectName(QStringLiteral("RoomTab"));
    button->setFocusPolicy(Qt::NoFocus);
    button->setCheckable(false);
    layout_->addWidget(button);
    tabs_.insert(roomId, button);
    connect(button, &QPushButton::clicked, this, [this, roomId] {
        // 当前房间也允许点击：被服务端踢出后停在“已连接、未进房”时，
        // 点击原房间标签即手动重新进房；已在房内时上层会忽略该事件。
        if (status_.contains(roomId) && status_.value(roomId).occupied()) {
            return;
        }
        if (!switchEnabled_ && roomId != currentRoom_) {
            return;
        }
        emit roomActivated(roomId);
    });
    refreshTab(roomId);
}

void RoomTabsBar::refreshTab(quint32 roomId)
{
    auto it = tabs_.find(roomId);
    if (it == tabs_.end()) {
        return;
    }
    QPushButton* button = it.value();
    const RoomStatus status = status_.value(roomId);

    QString text = QString::number(roomId);
    if (status.replicaCount > 0) {
        text += QStringLiteral("·%1").arg(status.replicaCount);
    }
    button->setText(text);

    const bool current = roomId == currentRoom_;
    const bool occupied = status.occupied();
    const QString state = current ? QStringLiteral("current")
                                  : (occupied ? QStringLiteral("occupied")
                                              : QStringLiteral("idle"));
    if (button->property("state").toString() != state) {
        button->setProperty("state", state);
        button->style()->unpolish(button);
        button->style()->polish(button);
    }
    // 可切换才启用；禁用态不响应 hover（符合“禁用不给高亮”），
    // 但提示文案仍由应用级 ToolTip 过滤显示，说明为什么现在不能切。
    const bool switchable = current || (switchEnabled_ && !occupied);
    button->setEnabled(switchable);
    button->setCursor(switchable ? Qt::PointingHandCursor : Qt::ArrowCursor);

    QString tip = QStringLiteral("房间 %1").arg(roomId);
    if (current) {
        tip += QStringLiteral("（当前）");
    } else if (occupied) {
        tip += QStringLiteral("（使用中，无法切换）");
    } else if (!switchEnabled_) {
        tip += QStringLiteral("（暂时无法切换：%1）")
                   .arg(switchDisabledReason_.isEmpty()
                            ? QStringLiteral("播放未结束")
                            : switchDisabledReason_);
    } else {
        tip += QStringLiteral("（空闲，点击切换）");
    }
    // 在线人数：主播在线 + 分播在线，随房间状态广播实时刷新。
    const int hostOnline = (status.hostPresent && status.hostOnline) ? 1 : 0;
    const int online = hostOnline + status.replicaOnlineCount;
    tip += QStringLiteral("\n在线 %1 人（主播 %2 / 分播 %3）")
               .arg(online)
               .arg(hostOnline)
               .arg(status.replicaOnlineCount);
    if (status.hostPresent && !status.hostOnline) {
        tip += QStringLiteral("\n主播已离线");
    }
    button->setToolTip(tip);
}

} // namespace syncplayer::player
