#include "RoomSelectionDialog.h"

#include <QCheckBox>
#include <QFont>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

namespace syncplayer::player {

RoomSelectionDialog::RoomSelectionDialog(protocol::RoomId initialRoom, bool initialHost,
                                         QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(QStringLiteral("选择房间"));
    setModal(true);
    setStyleSheet(QStringLiteral(
        "QDialog { background: #101418; }"
        "QLabel { color: #e8eef5; }"
        "QSpinBox { background: #1c242c; color: #ffffff; border: 1px solid #30414f;"
        "  border-radius: 8px; padding: 10px; font-size: 22px; min-height: 36px; }"
        "QPushButton { color: #ffffff; border-radius: 8px; padding: 12px 20px;"
        "  font-size: 18px; background: #2a3540; }"
        "QPushButton#primary { background: #2d6cdf; }"
        "QCheckBox { color: #e8eef5; font-size: 18px; spacing: 10px; }"));

    auto* title = new QLabel(QStringLiteral("SyncPlayer"), this);
    QFont titleFont = title->font();
    titleFont.setPointSize(22);
    titleFont.setBold(true);
    title->setFont(titleFont);

    auto* hint = new QLabel(QStringLiteral("请选择要加入的房间"), this);
    QFont hintFont = hint->font();
    hintFont.setPointSize(15);
    hint->setFont(hintFont);

    roomSpin_ = new QSpinBox(this);
    roomSpin_->setRange(0, 9999);
    roomSpin_->setSpecialValueText(QStringLiteral("自动（加入空闲房间）"));
    const int initialValue = initialRoom > 9999 ? 0 : static_cast<int>(initialRoom);
    roomSpin_->setValue(initialValue);
    roomSpin_->setAlignment(Qt::AlignCenter);

    // 常用房间号快捷入口，避免在电视/手机上输入数字。
    auto* quickRow = new QGridLayout();
    quickRow->setHorizontalSpacing(12);
    quickRow->setVerticalSpacing(10);
    auto* autoButton = new QPushButton(QStringLiteral("自动"), this);
    connect(autoButton, &QPushButton::clicked, this, [this] { roomSpin_->setValue(0); });
    quickRow->addWidget(autoButton, 0, 0);
    for (int room = 1; room <= 4; ++room) {
        auto* button = new QPushButton(QString::number(room), this);
        connect(button, &QPushButton::clicked, this, [this, room] { roomSpin_->setValue(room); });
        quickRow->addWidget(button, (room - 1) / 3, (room - 1) % 3);
    }

    // 角色在入房时确定：勾选即主播，不勾选为分播。
    hostCheck_ = new QCheckBox(QStringLiteral("作为主播进入（不勾选为分播）"), this);
    hostCheck_->setChecked(initialHost);

    auto* joinButton = new QPushButton(QStringLiteral("加入房间"), this);
    joinButton->setObjectName(QStringLiteral("primary"));
    joinButton->setDefault(true);
    connect(joinButton, &QPushButton::clicked, this, &QDialog::accept);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(24, 20, 24, 20);
    layout->setSpacing(12);
    layout->addWidget(title);
    layout->addWidget(hint);
    layout->addLayout(quickRow);
    layout->addWidget(roomSpin_);
    layout->addWidget(hostCheck_);
    layout->addWidget(joinButton);

    setMinimumSize(300, 300);
    adjustSize();
}

protocol::RoomId RoomSelectionDialog::selectedRoom() const
{
    return static_cast<protocol::RoomId>(roomSpin_->value());
}

bool RoomSelectionDialog::selectedHost() const
{
    return hostCheck_ != nullptr && hostCheck_->isChecked();
}

} // namespace syncplayer::player
