#include "DeviceManagerWindow.h"

#include "ServerUi.h"

#include <QAbstractItemView>
#include <QByteArray>
#include <QColor>
#include <QComboBox>
#include <QDateTime>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QTabWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>

namespace syncplayer::serverui {
namespace {

QString roleText(model::Role role)
{
    return role == model::Role::Host ? QStringLiteral("主播") : QStringLiteral("分播");
}

QString durationText(std::uint64_t us)
{
    if (us == 0) {
        return QStringLiteral("-");
    }
    const std::uint64_t totalMs = us / 1000;
    const std::uint64_t seconds = totalMs / 1000;
    return QStringLiteral("%1:%2.%3")
        .arg(seconds / 60, 2, 10, QLatin1Char('0'))
        .arg(seconds % 60, 2, 10, QLatin1Char('0'))
        .arg(totalMs % 1000, 3, 10, QLatin1Char('0'));
}

QString sizeText(std::uint64_t bytes)
{
    if (bytes == 0) {
        return QStringLiteral("-");
    }
    constexpr double kMB = 1024.0 * 1024.0;
    constexpr double kGB = kMB * 1024.0;
    if (static_cast<double>(bytes) >= kGB) {
        return QStringLiteral("%1 GB").arg(static_cast<double>(bytes) / kGB, 0, 'f', 2);
    }
    return QStringLiteral("%1 MB").arg(static_cast<double>(bytes) / kMB, 0, 'f', 2);
}

QString compactJson(const QJsonObject& object)
{
    return QString::fromUtf8(
        QJsonDocument(object).toJson(QJsonDocument::Compact));
}

} // namespace

DeviceManagerWindow::DeviceManagerWindow(IServerUiHost& host, QWidget* parent)
    : QWidget(parent)
    , host_(host)
{
    setObjectName(QStringLiteral("DeviceManagerWindow"));
    setWindowTitle(QStringLiteral("设备管理 - SyncPlayer 服务端"));
    // 独立顶层窗口：显式给不透明深色背景，避免继承主窗口样式后出现透明/不绘制。
    setAttribute(Qt::WA_StyledBackground, true);
    setAttribute(Qt::WA_TranslucentBackground, false);
    setStyleSheet(QStringLiteral(
        "#DeviceManagerWindow { background: #10151c; }"
        "#MaterialStatusLabel { color: #c9d6e8; }"));
    resize(1180, 720);

    QWidget* central = this;
    auto* root = new QVBoxLayout(central);
    root->setContentsMargins(12, 12, 12, 12);
    root->setSpacing(8);

    auto* filterRow = new QHBoxLayout();
    filterRow->addWidget(new QLabel(QStringLiteral("房间:"), central));
    roomFilter_ = new QComboBox(central);
    filterRow->addWidget(roomFilter_);
    filterRow->addSpacing(12);
    filterRow->addWidget(new QLabel(QStringLiteral("角色:"), central));
    roleFilter_ = new QComboBox(central);
    roleFilter_->addItem(QStringLiteral("全部"), -1);
    roleFilter_->addItem(QStringLiteral("主播"), 0);
    roleFilter_->addItem(QStringLiteral("分播"), 1);
    filterRow->addWidget(roleFilter_);
    filterRow->addStretch(1);
    auto* refreshButton = new QPushButton(QStringLiteral("刷新"), central);
    connect(refreshButton, &QPushButton::clicked, this, &DeviceManagerWindow::refresh);
    filterRow->addWidget(refreshButton);
    auto* exportButton = new QPushButton(QStringLiteral("导出当前设备 JSON"), central);
    connect(exportButton, &QPushButton::clicked, this, &DeviceManagerWindow::exportCurrent);
    filterRow->addWidget(exportButton);
    root->addLayout(filterRow);

    statusLabel_ = new QLabel(central);
    statusLabel_->setObjectName(QStringLiteral("MaterialStatusLabel"));
    root->addWidget(statusLabel_);

    auto* body = new QHBoxLayout();
    body->setSpacing(8);

    table_ = new QTableWidget(central);
    table_->setColumnCount(12);
    table_->setHorizontalHeaderLabels(
        {QStringLiteral("房间"), QStringLiteral("角色"), QStringLiteral("名称"),
         QStringLiteral("mac"), QStringLiteral("slot"), QStringLiteral("在线"),
         QStringLiteral("就绪"), QStringLiteral("停止"), QStringLiteral("状态"),
         QStringLiteral("协议"), QStringLiteral("音量"), QStringLiteral("会话")});
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setStretchLastSection(true);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::SingleSelection);
    table_->verticalHeader()->setVisible(false);
    connect(table_, &QTableWidget::itemSelectionChanged, this, [this] {
        const int row = table_->currentRow();
        selectedRow_ = row;
        fillDetails(row);
    });
    body->addWidget(table_, 3);

    auto* tabs = new QTabWidget(central);
    overviewTable_ = new QTableWidget(tabs);
    overviewTable_->setColumnCount(2);
    overviewTable_->setHorizontalHeaderLabels(
        {QStringLiteral("字段"), QStringLiteral("值")});
    overviewTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    overviewTable_->horizontalHeader()->setStretchLastSection(true);
    overviewTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    overviewTable_->verticalHeader()->setVisible(false);
    tabs->addTab(overviewTable_, QStringLiteral("概况"));

    configTable_ = new QTableWidget(tabs);
    configTable_->setColumnCount(2);
    configTable_->setHorizontalHeaderLabels(
        {QStringLiteral("配置项"), QStringLiteral("值")});
    configTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    configTable_->horizontalHeader()->setStretchLastSection(true);
    configTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    configTable_->verticalHeader()->setVisible(false);
    tabs->addTab(configTable_, QStringLiteral("配置"));

    stateView_ = new QPlainTextEdit(tabs);
    stateView_->setReadOnly(true);
    stateView_->setLineWrapMode(QPlainTextEdit::NoWrap);
    tabs->addTab(stateView_, QStringLiteral("SyncState"));
    body->addWidget(tabs, 2);

    root->addLayout(body, 1);

    connect(roomFilter_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { rebuildTable(); });
    connect(roleFilter_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { rebuildTable(); });

    timer_ = new QTimer(this);
    timer_->setInterval(500);
    connect(timer_, &QTimer::timeout, this, &DeviceManagerWindow::refresh);
    timer_->start();

    refresh();
}

void DeviceManagerWindow::refresh()
{
    lastState_ = host_.syncState();
    rebuildFilters();
    rebuildTable();
}

void DeviceManagerWindow::rebuildFilters()
{
    const int previousRoom = roomFilter_->currentData().toInt();
    std::vector<std::uint64_t> roomIds;
    for (const model::RoomState& room : lastState_.rooms) {
        roomIds.push_back(room.room.roomId);
    }
    std::sort(roomIds.begin(), roomIds.end());
    roomIds.erase(std::unique(roomIds.begin(), roomIds.end()), roomIds.end());

    QStringList items;
    items.push_back(QStringLiteral("全部"));
    for (const std::uint64_t roomId : roomIds) {
        items.push_back(QString::number(roomId));
    }
    QStringList current;
    for (int i = 0; i < roomFilter_->count(); ++i) {
        current.push_back(roomFilter_->itemText(i));
    }
    if (current == items) {
        return;
    }
    QSignalBlocker blocker(roomFilter_);
    roomFilter_->clear();
    roomFilter_->addItem(QStringLiteral("全部"), 0);
    for (const std::uint64_t roomId : roomIds) {
        roomFilter_->addItem(QString::number(roomId), static_cast<int>(roomId));
    }
    const int restored = roomFilter_->findData(previousRoom);
    roomFilter_->setCurrentIndex(restored >= 0 ? restored : 0);
}

bool DeviceManagerWindow::rowVisible(std::size_t roomIndex,
                                     const model::PlayerState& player) const
{
    const std::uint64_t roomId = lastState_.rooms[roomIndex].room.roomId;
    const int filterRoom = roomFilter_->currentData().toInt();
    if (filterRoom != 0 && static_cast<std::uint64_t>(filterRoom) != roomId) {
        return false;
    }
    const int filterRole = roleFilter_->currentData().toInt();
    if (filterRole == 0 && player.role != model::Role::Host) {
        return false;
    }
    if (filterRole == 1 && player.role != model::Role::Replica) {
        return false;
    }
    return true;
}

void DeviceManagerWindow::rebuildTable()
{
    const RowKey previous = selectedRow_ >= 0 ? keyAt(selectedRow_) : RowKey{};
    const bool hasPrevious = selectedRow_ >= 0;
    rowKeys_.clear();

    table_->setRowCount(0);
    for (std::size_t roomIndex = 0; roomIndex < lastState_.rooms.size(); ++roomIndex) {
        const model::RoomState& room = lastState_.rooms[roomIndex];
        for (const model::PlayerState& player : room.players) {
            if (!rowVisible(roomIndex, player)) {
                continue;
            }
            const int row = table_->rowCount();
            table_->insertRow(row);
            rowKeys_.push_back({room.room.roomId, player.role, player.sessionId});
            const QStringList values{
                QString::number(room.room.roomId),
                roleText(player.role),
                QString::fromStdString(player.name),
                QString::fromStdString(player.mac),
                QString::number(player.slot),
                player.online ? QStringLiteral("是") : QStringLiteral("否"),
                player.ready ? QStringLiteral("是") : QStringLiteral("否"),
                player.stopped ? QStringLiteral("是") : QStringLiteral("否"),
                QString::fromLatin1(model::toString(player.clientState)),
                QString::number(player.protocolMinor),
                player.audio.known
                    ? (player.audio.muted
                           ? QStringLiteral("%1 (静音)").arg(player.audio.volume)
                           : QString::number(player.audio.volume))
                    : QStringLiteral("-"),
                QString::fromStdString(player.sessionId)};
            for (int column = 0; column < values.size(); ++column) {
                auto* item = new QTableWidgetItem(values[column]);
                if (!player.online) {
                    item->setForeground(QColor(0x88, 0x88, 0x88));
                }
                table_->setItem(row, column, item);
            }
        }
    }

    statusLabel_->setText(
        QStringLiteral("在线会话 %1 条，共 %2 个房间，更新于 %3")
            .arg(table_->rowCount())
            .arg(lastState_.rooms.size())
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"))));

    int target = -1;
    if (hasPrevious) {
        target = findRow(previous);
    }
    if (target < 0 && table_->rowCount() > 0) {
        target = 0;
    }
    selectedRow_ = target;
    if (target >= 0) {
        table_->selectRow(target);
        fillDetails(target);
    } else {
        clearDetails();
    }
}

void DeviceManagerWindow::fillDetails(int row)
{
    if (row < 0 || row >= table_->rowCount() ||
        static_cast<std::size_t>(row) >= rowKeys_.size()) {
        clearDetails();
        return;
    }
    const RowKey key = rowKeys_[static_cast<std::size_t>(row)];
    for (const model::RoomState& room : lastState_.rooms) {
        if (room.room.roomId != key.roomId) {
            continue;
        }
        for (const model::PlayerState& player : room.players) {
            if (player.sessionId != key.sessionId || player.role != key.role) {
                continue;
            }
            QStringList overview{
                QStringLiteral("房间"), QString::number(room.room.roomId),
                QStringLiteral("房间 GUID"), QString::fromStdString(room.room.roomGuid),
                QStringLiteral("角色"), roleText(player.role),
                QStringLiteral("名称"), QString::fromStdString(player.name),
                QStringLiteral("mac"), QString::fromStdString(player.mac),
                QStringLiteral("槽位"), QString::number(player.slot),
                QStringLiteral("在线"), player.online ? QStringLiteral("是")
                                                       : QStringLiteral("否"),
                QStringLiteral("就绪"), player.ready ? QStringLiteral("是")
                                                      : QStringLiteral("否"),
                QStringLiteral("已停止"), player.stopped ? QStringLiteral("是")
                                                          : QStringLiteral("否"),
                QStringLiteral("客户端状态"),
                QString::fromLatin1(model::toString(player.clientState)),
                QStringLiteral("协议次版本"), QString::number(player.protocolMinor),
                QStringLiteral("会话"), QString::fromStdString(player.sessionId),
                QStringLiteral("端点 GUID"), QString::fromStdString(player.endpointGuid),
                QStringLiteral("代次"), QString::number(player.generation),
                QStringLiteral("音量"),
                player.audio.known ? QString::number(player.audio.volume)
                                   : QStringLiteral("-"),
                QStringLiteral("静音"), player.audio.muted ? QStringLiteral("是")
                                                            : QStringLiteral("否"),
                QStringLiteral("素材"),
                player.mac.empty() ? QStringLiteral("-")
                                   : QString::fromStdString(room.media.materialName),
                QStringLiteral("时间线阶段"),
                QString::fromLatin1(model::toString(room.timeline.phase)),
                QStringLiteral("位置"), durationText(room.timeline.positionUs),
                QStringLiteral("时长"), durationText(room.timeline.durationUs),
                QStringLiteral("服务端主机"),
                QString::fromStdString(player.config.serverHost),
                QStringLiteral("控制端口"), QString::number(player.config.serverPort),
                QStringLiteral("文件端口"), QString::number(player.config.filePort),
                QStringLiteral("视频解码"),
                QString::fromStdString(player.config.videoDecode),
                QStringLiteral("灯光目标数"),
                QString::number(player.config.lightingTargets.size()),
                QStringLiteral("最近错误"), QString::fromStdString(player.lastError)};
            overviewTable_->setRowCount(overview.size() / 2);
            for (int i = 0; i + 1 < overview.size(); i += 2) {
                overviewTable_->setItem(i / 2, 0, new QTableWidgetItem(overview[i]));
                overviewTable_->setItem(i / 2, 1, new QTableWidgetItem(overview[i + 1]));
            }

            const QJsonObject configObject =
                QJsonDocument::fromJson(
                    QByteArray::fromStdString(player.config.toJson()))
                    .object();
            configTable_->setRowCount(configObject.size());
            int configRow = 0;
            for (auto it = configObject.begin(); it != configObject.end(); ++it) {
                configTable_->setItem(configRow, 0, new QTableWidgetItem(it.key()));
                const QJsonValue value = it.value();
                QString text;
                if (value.isArray()) {
                    text = compactJson(QJsonObject{{it.key(), value}});
                } else if (value.isBool()) {
                    text = value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
                } else if (value.isString()) {
                    text = value.toString();
                } else {
                    text = QString::number(value.toDouble());
                }
                configTable_->setItem(configRow, 1, new QTableWidgetItem(text));
                ++configRow;
            }

            const QJsonObject roomObject =
                QJsonDocument::fromJson(
                    QByteArray::fromStdString(room.toJson()))
                    .object();
            stateView_->setPlainText(QString::fromUtf8(
                QJsonDocument(roomObject).toJson(QJsonDocument::Indented)));
            return;
        }
    }
    clearDetails();
}

void DeviceManagerWindow::clearDetails()
{
    overviewTable_->setRowCount(0);
    configTable_->setRowCount(0);
    stateView_->clear();
}

DeviceManagerWindow::RowKey DeviceManagerWindow::keyAt(int row) const
{
    if (row < 0 || static_cast<std::size_t>(row) >= rowKeys_.size()) {
        return {};
    }
    return rowKeys_[static_cast<std::size_t>(row)];
}

int DeviceManagerWindow::findRow(const RowKey& key) const
{
    for (std::size_t i = 0; i < rowKeys_.size(); ++i) {
        if (rowKeys_[i].roomId == key.roomId && rowKeys_[i].role == key.role &&
            rowKeys_[i].sessionId == key.sessionId) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void DeviceManagerWindow::exportCurrent()
{
    const int row = table_->currentRow();
    if (row < 0 || static_cast<std::size_t>(row) >= rowKeys_.size()) {
        QMessageBox::information(this, QStringLiteral("导出"),
                                 QStringLiteral("请先选择一个在线会话"));
        return;
    }
    const RowKey key = rowKeys_[static_cast<std::size_t>(row)];
    for (const model::RoomState& room : lastState_.rooms) {
        if (room.room.roomId != key.roomId) {
            continue;
        }
        for (const model::PlayerState& player : room.players) {
            if (player.sessionId != key.sessionId || player.role != key.role) {
                continue;
            }
            QJsonObject root;
            root.insert(QStringLiteral("player"),
                        QJsonDocument::fromJson(
                            QByteArray::fromStdString(player.toJson()))
                            .object());
            root.insert(QStringLiteral("room"),
                        QJsonDocument::fromJson(
                            QByteArray::fromStdString(room.toJson()))
                            .object());
            const QString suggested =
                QStringLiteral("syncstate-%1-%2.json")
                    .arg(QString::fromStdString(player.mac.empty()
                                                    ? player.sessionId
                                                    : player.mac),
                         roleText(player.role));
            const QString path = QFileDialog::getSaveFileName(
                this, QStringLiteral("导出 SyncState"), suggested,
                QStringLiteral("JSON (*.json)"));
            if (path.isEmpty()) {
                return;
            }
            QSaveFile file(path);
            if (!file.open(QIODevice::WriteOnly)) {
                QMessageBox::warning(this, QStringLiteral("导出"),
                                     QStringLiteral("无法写入文件：%1").arg(path));
                return;
            }
            file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
            if (!file.commit()) {
                QMessageBox::warning(this, QStringLiteral("导出"),
                                     QStringLiteral("保存失败：%1").arg(path));
            }
            return;
        }
    }
}

} // namespace syncplayer::serverui
