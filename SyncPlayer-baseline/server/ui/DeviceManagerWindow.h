#pragma once

#include <QWidget>
#include <QString>
#include <QStringList>

#include <vector>

#include "syncplayer/model/SyncState.h"
#include "syncplayer/protocol/WireTypes.h"

class QComboBox;
class QLabel;
class QPlainTextEdit;
class QTableWidget;
class QTimer;

namespace syncplayer::serverui {

class IServerUiHost;

// 设备管理窗口（只读）：集中展示在线主播/分播的 SyncState。
// 数据全部来自 IServerUiHost::syncState()，不持有任何业务对象。
class DeviceManagerWindow final : public QWidget {
    Q_OBJECT

public:
    explicit DeviceManagerWindow(IServerUiHost& host, QWidget* parent = nullptr);

private:
    struct RowKey {
        protocol::RoomId roomId = 0;
        model::Role role = model::Role::Replica;
        std::string sessionId;
    };

    void refresh();
    void rebuildTable();
    void rebuildFilters();
    void fillDetails(int row);
    void clearDetails();
    void exportCurrent();
    RowKey keyAt(int row) const;
    int findRow(const RowKey& key) const;
    bool rowVisible(std::size_t roomIndex, const model::PlayerState& player) const;

    IServerUiHost& host_;

    QComboBox* roomFilter_ = nullptr;
    QComboBox* roleFilter_ = nullptr;
    QTableWidget* table_ = nullptr;
    QLabel* statusLabel_ = nullptr;
    QTableWidget* overviewTable_ = nullptr;
    QTableWidget* configTable_ = nullptr;
    QPlainTextEdit* stateView_ = nullptr;
    QTimer* timer_ = nullptr;

    std::vector<RowKey> rowKeys_;
    model::SyncState lastState_;
    int selectedRow_ = -1;
};

} // namespace syncplayer::serverui
