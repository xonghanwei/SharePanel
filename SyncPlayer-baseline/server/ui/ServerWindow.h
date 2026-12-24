#pragma once

#include <QPoint>
#include <QString>
#include <QStringList>

#include <memory>
#include <vector>

#include <QWidget>

#include "syncplayer/protocol/WireTypes.h"

#include "ServerUi.h"

class QComboBox;
class QEvent;
class QLabel;
class QPushButton;
class QSlider;
class QTableWidget;
class QPlainTextEdit;
class QTabWidget;
class QTimer;

namespace syncplayer::lighting_ui {
class AssetLibraryPage;
class LightingStudioController;
class RecordPage;
} // namespace syncplayer::lighting_ui

namespace syncplayer::model {
struct AudioState;
}

namespace syncplayer::serverui {

class DeviceManagerWindow;

// 服务端管理界面（Qt Widgets 实现）：只负责显示与发命令。
// 通过 IServerUiHost 拿只读视图、发命令；不持有、不访问任何业务对象。
class ServerWindow final : public QWidget {
    Q_OBJECT

public:
    explicit ServerWindow(IServerUiHost& host, QWidget* parent = nullptr);
    ~ServerWindow() override;

protected:
    // 无系统标题栏：顶栏的拖动、双击最大化由这里处理。
    bool eventFilter(QObject* watched, QEvent* event) override;
    // 无边框窗口自己裁出四角圆角。
    void resizeEvent(QResizeEvent* event) override;

private:
    void toggleMaximized();
    void openMaterialWindow();
    void openDeviceManager();
    void toggleLogPanel();
    void tick();
    void refreshView();
    // 会话表“音量 vol”列：按行维护滑块控件，行身份变化时才重建。
    void updateVolumeCell(int row, protocol::RoomId roomId,
                          protocol::Role role, protocol::Guid sessionId,
                          bool online, const model::AudioState& audio);
    // 音量回执保护：记录刚下发的目标值，短时间内忽略旧值回传。
    void markVolumePending(protocol::RoomId roomId, protocol::Role role,
                           const protocol::Guid& sessionId, int value);
    static QString volumeKeyFor(protocol::RoomId roomId, protocol::Role role,
                                const protocol::Guid& sessionId);
    // 会话表“操作”列：踢出该会话（主播/分播通用），在线时才可用。
    void updateKickCell(int row, protocol::RoomId roomId,
                        const servercore::SessionView& info);
    // 灯光库明细：从灯光控制器汇总后交给核心缓存并安排下发。
    void rebuildLightingLibrary();
    void refreshLightingMaterials();
    void refreshMaterialsTable(const servercore::ServerViewData& view);
    void updateDeleteMaterialButton();
    void deleteSelectedMaterial();
    void addMaterials();
    void addMaterialsFromFolder();
    void addUsbMaterials();
    void openLogCenter();
    void appendLog(const QString& text);
    void selectRoom(int index);
    // 切换当前房间的播放模式（同步锁定/跟随），仅空闲时可切换。
    void applyRoomMode();
    // 主播手动起播：管家校验素材、全员回执与阶段后立即下发 Scheduled。
    void manualStartSelectedRoom();
    void applyListenSettings();
    void populateListenSelectors();
    // 重新枚举本机 IPv4 地址（展开下拉框前刷新，插拔网卡无需重启）。
    void refreshBindAddresses();
    // 把核心回报的实际监听参数同步到界面控件。
    void syncListenSelectors(const servercore::ServerViewData& view);
    QString selectedMaterialText(const servercore::ServerViewData& view) const;
    QString listenerText(const servercore::ServerViewData& view) const;

    // 逻辑宿主：只暴露只读视图与命令，不创建、不持有其生命周期。
    IServerUiHost& host_;

    std::vector<protocol::RoomId> roomIds_;
    protocol::RoomId selectedRoom_ = 1;

    QLabel* listenerLabel_ = nullptr;
    QLabel* roomLabel_ = nullptr;
    QLabel* materialStatusLabel_ = nullptr;
    QComboBox* bindSelector_ = nullptr;
    QComboBox* portSelector_ = nullptr;
    QComboBox* roomSelector_ = nullptr;
    QComboBox* modeSelector_ = nullptr;
    QPushButton* manualStartButton_ = nullptr;
    QTableWidget* table_ = nullptr;
    QTableWidget* materialTable_ = nullptr;

    // 音量列：行身份（房间+角色+会话）用于判断是否需要重建单元格控件。
    struct SessionRowKey {
        protocol::RoomId roomId = 0;
        protocol::Role role = protocol::Role::Replica;
        protocol::Guid sessionId{};
        // 在线状态变化时重建按钮，避免“踢出”按钮对离线会话仍可点击。
        bool online = false;
        bool operator==(const SessionRowKey& other) const
        {
            return roomId == other.roomId && role == other.role &&
                sessionId == other.sessionId && online == other.online;
        }
    };
    std::vector<SessionRowKey> volumeRowKeys_;
    // 防抖：拖动停止 150ms 后下发，避免刷屏。
    QTimer* volumeDebounceTimer_ = nullptr;
    bool volumeSendPending_ = false;
    protocol::RoomId pendingVolumeRoom_ = 0;
    protocol::Role pendingVolumeRole_ = protocol::Role::Replica;
    protocol::Guid pendingVolumeSessionId_{};
    int pendingVolumeValue_ = 100;
    bool pendingVolumeMuted_ = false;
    // 松手后等待客户端回执期间，忽略旧值回传，避免滑块先回弹再跳回。
    QString volumePendingKey_;
    int volumePendingValue_ = -1;
    qint64 volumePendingUntilMs_ = 0;
    QPushButton* deleteMaterialButton_ = nullptr;
    QPlainTextEdit* logView_ = nullptr;
    QTimer* timer_ = nullptr;
    // 自绘顶栏（拖动/窗口按钮）与素材库子窗口。
    QWidget* header_ = nullptr;
    QWidget* materialWindow_ = nullptr;
    QWidget* materialHeader_ = nullptr;
    QTabWidget* materialTabs_ = nullptr;
    // 设备管理窗口：独立顶层窗口，只读展示在线会话的 SyncState。
    DeviceManagerWindow* deviceManagerWindow_ = nullptr;
    // 灯光库与录制页：界面侧控制器，只读写灯光目录与关联表。
    std::unique_ptr<lighting_ui::LightingStudioController> lightingController_;
    lighting_ui::AssetLibraryPage* lightingPage_ = nullptr;
    lighting_ui::RecordPage* recordPage_ = nullptr;
    QWidget* statusBar_ = nullptr;
    QLabel* clockLabel_ = nullptr;
    QTimer* clockTimer_ = nullptr;
    QPushButton* logToggleButton_ = nullptr;
    bool logVisible_ = false;
    bool dragging_ = false;
    QPoint dragOffset_;
};

} // namespace syncplayer::serverui
