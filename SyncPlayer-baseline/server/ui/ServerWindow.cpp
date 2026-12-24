#include "ServerWindow.h"

#include "DeviceManagerWindow.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <functional>

#include <QAbstractSocket>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHash>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHostAddress>
#include <QIcon>
#include <QIntValidator>
#include <QLabel>
#include <QLinearGradient>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QMouseEvent>
#include <QNetworkAddressEntry>
#include <QNetworkInterface>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegion>
#include <QResizeEvent>
#include <QSignalBlocker>
#include <QSizeGrip>
#include <QSlider>
#include <QStringList>
#include <QTableWidget>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QVector>

#include <algorithm>
#include <vector>

#include "syncplayer/lighting/LightingAssetStore.h"
#include "syncplayer/lighting_ui/AssetLibraryPage.h"
#include "syncplayer/lighting_ui/LightingStudioController.h"
#include "syncplayer/lighting_ui/RecordPage.h"
#include "syncplayer/lighting_ui/ReplayDialog.h"
#include "syncplayer/log/Log.h"
#include "syncplayer/log/LogWindow.h"
#include "syncplayer/model/SyncState.h"

#include "ServerUi.h"

using namespace syncplayer;
using namespace syncplayer::protocol;

namespace syncplayer::serverui {
namespace {

// 工具栏图标：项目没有位图资源，这里用 QPainter 画一套单色线性图标，
// 颜色跟随皮肤的浅色文字，避免系统标准图标在深色底上看不清。
QPixmap toolbarIcon(const QString& kind, int size = 16)
{
    QPixmap pixmap(size, size);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    QPen pen(QColor(0xc9, 0xd6, 0xe8));
    pen.setWidthF(1.3);
    pen.setCapStyle(Qt::RoundCap);
    pen.setJoinStyle(Qt::RoundJoin);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);

    if (kind == QLatin1String("folder")) {
        QPainterPath path;
        path.moveTo(2.0, 4.5);
        path.lineTo(6.0, 4.5);
        path.lineTo(7.5, 6.5);
        path.lineTo(14.0, 6.5);
        path.lineTo(14.0, 12.5);
        path.lineTo(2.0, 12.5);
        path.closeSubpath();
        painter.drawPath(path);
    } else if (kind == QLatin1String("list")) {
        for (int index = 0; index < 3; ++index) {
            const qreal y = 4.5 + index * 3.5;
            painter.drawLine(QPointF(3.0, y), QPointF(13.0, y));
        }
    } else if (kind == QLatin1String("doc")) {
        painter.drawRoundedRect(QRectF(3.5, 2.0, 9.0, 12.0), 1.5, 1.5);
        for (int index = 0; index < 3; ++index) {
            const qreal y = 5.5 + index * 3.0;
            painter.drawLine(QPointF(5.5, y), QPointF(10.5, y));
        }
    } else if (kind == QLatin1String("refresh")) {
        painter.drawArc(QRectF(2.5, 2.5, 11.0, 11.0), 45 * 16, 280 * 16);
        painter.drawLine(QPointF(13.4, 2.4), QPointF(13.4, 6.0));
        painter.drawLine(QPointF(13.4, 6.0), QPointF(9.8, 6.0));
    } else if (kind == QLatin1String("plus")) {
        painter.drawLine(QPointF(8.0, 3.0), QPointF(8.0, 13.0));
        painter.drawLine(QPointF(3.0, 8.0), QPointF(13.0, 8.0));
    } else if (kind == QLatin1String("usb")) {
        painter.drawRoundedRect(QRectF(6.0, 1.5, 4.0, 4.5), 1.0, 1.0);
        painter.drawRoundedRect(QRectF(4.0, 6.0, 8.0, 8.5), 1.5, 1.5);
        painter.drawLine(QPointF(6.5, 9.0), QPointF(6.5, 11.5));
        painter.drawLine(QPointF(9.5, 9.0), QPointF(9.5, 11.5));
    } else if (kind == QLatin1String("trash")) {
        painter.drawLine(QPointF(3.0, 4.5), QPointF(13.0, 4.5));
        painter.drawRect(QRectF(6.5, 2.0, 3.0, 2.0));
        QPainterPath body;
        body.moveTo(4.5, 4.5);
        body.lineTo(5.5, 13.5);
        body.lineTo(10.5, 13.5);
        body.lineTo(11.5, 4.5);
        painter.drawPath(body);
        painter.drawLine(QPointF(7.0, 7.0), QPointF(7.0, 11.5));
        painter.drawLine(QPointF(9.0, 7.0), QPointF(9.0, 11.5));
    } else if (kind == QLatin1String("signal")) {
        painter.drawArc(QRectF(2.5, 3.0, 11.0, 11.0), 45 * 16, 90 * 16);
        painter.drawArc(QRectF(5.0, 5.5, 6.0, 6.0), 45 * 16, 90 * 16);
        painter.setBrush(pen.color());
        painter.drawEllipse(QPointF(8.0, 11.5), 1.2, 1.2);
    }
    return pixmap;
}

QIcon toolbarButtonIcon(const QString& kind)
{
    return QIcon(toolbarIcon(kind));
}

// 应用图标：深蓝渐变圆角方块 + 白色播放三角（项目没有 .ico 资源，直接绘制）
QPixmap appIconPixmap(int size)
{
    QPixmap pixmap(size, size);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    QLinearGradient gradient(0, 0, 0, size);
    gradient.setColorAt(0.0, QColor(0x3d, 0x86, 0xf5));
    gradient.setColorAt(1.0, QColor(0x1d, 0x4c, 0xa6));
    painter.setPen(Qt::NoPen);
    painter.setBrush(gradient);
    painter.drawRoundedRect(QRectF(0, 0, size, size), size * 0.24, size * 0.24);
    QPainterPath triangle;
    triangle.moveTo(size * 0.34, size * 0.25);
    triangle.lineTo(size * 0.78, size * 0.5);
    triangle.lineTo(size * 0.34, size * 0.75);
    triangle.closeSubpath();
    painter.setBrush(QColor(255, 255, 255, 235));
    painter.drawPath(triangle);
    return pixmap;
}

QIcon appIcon()
{
    QIcon icon;
    for (int size : {16, 24, 32, 48, 64, 128, 256}) {
        icon.addPixmap(appIconPixmap(size));
    }
    return icon;
}

// 监听地址下拉框：每次展开前重新枚举本机网卡，插拔网络后无需重启。
class AddressComboBox final : public QComboBox
{
public:
    explicit AddressComboBox(QWidget* parent = nullptr)
        : QComboBox(parent)
    {
    }

    std::function<void()> onPopup;

    void showPopup() override
    {
        if (onPopup) {
            onPopup();
        }
        QComboBox::showPopup();
    }
};

const char* phaseName(Phase phase)
{
    switch (phase) {
    case Phase::Idle:
        return "空闲";
    case Phase::Loaded:
        return "已加载";
    case Phase::Playing:
        return "播放中";
    case Phase::Paused:
        return "暂停";
    case Phase::Preparing:
        return "准备中";
    case Phase::Scheduled:
        return "待起播";
    case Phase::Stopping:
        return "收尾中";
    }
    return "未知";
}

QString roleName(Role role)
{
    return role == Role::Host ? QStringLiteral("主播") : QStringLiteral("分播");
}

// 播放模式：0=顺序（播一次，到尾停）、1=列表循环、2=单曲循环。
QString playbackLoopName(std::uint8_t loop)
{
    switch (loop) {
    case 0:
        return QStringLiteral("顺序");
    case 1:
        return QStringLiteral("列表循环");
    case 2:
        return QStringLiteral("单曲循环");
    default:
        return QStringLiteral("未知");
    }
}

QString maskText(std::uint8_t mask)
{
    return QStringLiteral("0x%1").arg(mask, 2, 16, QLatin1Char('0')).toUpper().replace("0X", "0x");
}

QString formatPosition(protocol::PositionUs positionUs)
{
    const qint64 seconds = static_cast<qint64>(positionUs / 1'000'000);
    return QStringLiteral("%1:%2")
        .arg(seconds / 60, 2, 10, QChar('0'))
        .arg(seconds % 60, 2, 10, QChar('0'));
}

const servercore::RoomView* findRoom(const servercore::ServerViewData& view,
                                     protocol::RoomId roomId)
{
    for (const servercore::RoomView& room : view.rooms) {
        if (room.roomId == roomId) {
            return &room;
        }
    }
    return nullptr;
}

// 状态聚合开关：默认开启；SYNC_PLAYER_STATE_JSON=0/false/off/no 时回退旧视图。
bool syncStateJsonEnabled()
{
    static const bool enabled = [] {
        const char* value = std::getenv("SYNC_PLAYER_STATE_JSON");
        if (value == nullptr || *value == '\0') {
            return true;
        }
        std::string text(value);
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return !(text == "0" || text == "false" || text == "off" || text == "no");
    }();
    return enabled;
}

// 聚合结构里的 GUID 是带连字符的小写形式；与 protocol::Guid 对齐后用于会话匹配。
QString modelGuid(const protocol::Guid& guid)
{
    const QString hex = QString::fromStdString(protocol::guidToHex(guid));
    if (hex.size() != 32) {
        return hex;
    }
    return hex.left(8) + QLatin1Char('-') + hex.mid(8, 4) + QLatin1Char('-') +
        hex.mid(12, 4) + QLatin1Char('-') + hex.mid(16, 4) + QLatin1Char('-') +
        hex.mid(20);
}

const model::RoomState* findRoomState(const model::SyncState& state,
                                      protocol::RoomId roomId)
{
    for (const model::RoomState& room : state.rooms) {
        if (room.room.roomId == roomId) {
            return &room;
        }
    }
    return nullptr;
}

const model::PlayerState* findPlayer(const model::RoomState& room,
                                     const protocol::Guid& sessionId)
{
    const std::string wanted = modelGuid(sessionId).toStdString();
    for (const model::PlayerState& player : room.players) {
        if (player.sessionId == wanted) {
            return &player;
        }
    }
    return nullptr;
}

// 会话表“当前播放素材”列：素材名 + 播放位置 + 阶段 + 播放列表进度。
QString playbackCellText(const servercore::ServerViewData& view,
                         const servercore::RoomView& room)
{
    if (room.phase == Phase::Idle || room.materialHash.isEmpty()) {
        return QStringLiteral("-");
    }
    QString name = room.materialHash.left(12);
    int playlistIndex = -1;
    for (std::size_t index = 0; index < view.materials.size(); ++index) {
        if (view.materials[index].sha256 == room.materialHash) {
            name = view.materials[index].materialId;
            playlistIndex = static_cast<int>(index);
            break;
        }
    }

    QStringList parts{name};
    if (room.phase == Phase::Playing || room.phase == Phase::Paused) {
        parts.push_back(formatPosition(room.positionUs));
        if (room.stale) {
            parts.push_back(QStringLiteral("等待主播快照"));
        }
    }
    parts.push_back(QString::fromUtf8(phaseName(room.phase)));
    if (playlistIndex >= 0) {
        parts.push_back(QStringLiteral("%1/%2").arg(playlistIndex + 1).arg(view.materials.size()));
    }
    return parts.join(QStringLiteral(" · "));
}

void setCell(QTableWidget* table, int row, int column, const QString& text)
{
    QTableWidgetItem* item = table->item(row, column);
    if (item == nullptr) {
        table->setItem(row, column, new QTableWidgetItem(text));
    } else if (item->text() != text) {
        item->setText(text);
    }
}

} // namespace

ServerWindow::ServerWindow(IServerUiHost& host, QWidget* parent)
    : QWidget(parent)
    , host_(host)
{
    // 只读视图：构造期取一次配置房间/素材目录/端口，之后全部走 host_.view()。
    const servercore::ServerViewData bootstrapView = host_.view();
    roomIds_ = bootstrapView.roomIds;
    if (roomIds_.empty()) {
        roomIds_.push_back(1);
    }
    selectedRoom_ = roomIds_.front();

    setObjectName(QStringLiteral("ServerWindow"));
    setWindowTitle(QStringLiteral("SyncPlayer 服务端"));
    // 无系统标题栏：自绘顶栏负责拖动与窗口按钮，底部用 QSizeGrip 提供缩放。
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
    setAttribute(Qt::WA_StyledBackground, true);
    setStyleSheet(QStringLiteral(
        "#ServerWindow { background: #10151c; border: 1px solid #2a3444; border-radius: 10px; }"
        "#ServerHeader { background: #161d27; border-bottom: 1px solid #2a3444; }"
        "#ServerTitle { color: #dce6f2; font-size: 14px; font-weight: 600; }"
        "#MaterialWindow { background: #10151c; border: 1px solid #2a3444; border-radius: 8px; }"
        "#StatusBar { background: #0d1219; border-top: 1px solid #2a3444; }"
        "#StatusHint { color: rgba(190, 205, 225, 130); }"
        "#StatusClock { color: #c9d6e8; }"
        "QComboBox::down-arrow { image: none; width: 0px; height: 0px;"
        " border-left: 4px solid transparent; border-right: 4px solid transparent;"
        " border-top: 6px solid #9fb2cc; margin-right: 6px; }"));
    setMinimumSize(880, 560);
    resize(1080, 760);
    setWindowIcon(appIcon());

    header_ = new QWidget(this);
    header_->setObjectName(QStringLiteral("ServerHeader"));
    header_->setFixedHeight(42);
    header_->installEventFilter(this);
    auto* headerLayout = new QHBoxLayout(header_);
    headerLayout->setContentsMargins(14, 0, 8, 0);
    headerLayout->setSpacing(8);
    auto* titleLabel = new QLabel(QStringLiteral("SyncPlayer 服务端"), header_);
    titleLabel->setObjectName(QStringLiteral("ServerTitle"));
    titleLabel->installEventFilter(this);
    auto* iconLabel = new QLabel(header_);
    iconLabel->setPixmap(appIconPixmap(20));
    iconLabel->setFixedSize(20, 20);
    headerLayout->addWidget(iconLabel);
    headerLayout->addWidget(titleLabel);
    headerLayout->addStretch();
    auto* minimizeButton = new QPushButton(QStringLiteral("—"), header_);
    minimizeButton->setObjectName(QStringLiteral("WinButton"));
    minimizeButton->setToolTip(QStringLiteral("最小化"));
    minimizeButton->setFocusPolicy(Qt::NoFocus);
    connect(minimizeButton, &QPushButton::clicked, this, &QWidget::showMinimized);
    auto* maximizeButton = new QPushButton(QStringLiteral("□"), header_);
    maximizeButton->setObjectName(QStringLiteral("WinButton"));
    maximizeButton->setToolTip(QStringLiteral("最大化/还原"));
    maximizeButton->setFocusPolicy(Qt::NoFocus);
    connect(maximizeButton, &QPushButton::clicked, this, &ServerWindow::toggleMaximized);
    auto* closeButton = new QPushButton(QStringLiteral("×"), header_);
    closeButton->setObjectName(QStringLiteral("WinCloseButton"));
    closeButton->setToolTip(QStringLiteral("关闭"));
    closeButton->setFocusPolicy(Qt::NoFocus);
    connect(closeButton, &QPushButton::clicked, this, &QWidget::close);
    headerLayout->addWidget(minimizeButton);
    headerLayout->addWidget(maximizeButton);
    headerLayout->addWidget(closeButton);

    listenerLabel_ = new QLabel(this);
    roomLabel_ = new QLabel(this);
    // 素材库子窗口：素材列表与操作按钮全部移到这里，主窗口只保留会话表。
    materialWindow_ = new QWidget(this, Qt::Tool | Qt::FramelessWindowHint);
    materialWindow_->setObjectName(QStringLiteral("MaterialWindow"));
    materialWindow_->setAttribute(Qt::WA_StyledBackground, true);
    materialWindow_->setWindowTitle(QStringLiteral("素材库 - SyncPlayer 服务端"));
    materialWindow_->installEventFilter(this);
    materialWindow_->resize(1100, 640);
    materialHeader_ = new QWidget(materialWindow_);
    materialHeader_->setObjectName(QStringLiteral("ServerHeader"));
    materialHeader_->setFixedHeight(36);
    materialHeader_->installEventFilter(this);
    auto* materialHeaderLayout = new QHBoxLayout(materialHeader_);
    materialHeaderLayout->setContentsMargins(12, 0, 6, 0);
    materialHeaderLayout->setSpacing(8);
    auto* materialTitle = new QLabel(QStringLiteral("素材库"), materialHeader_);
    materialTitle->setObjectName(QStringLiteral("ServerTitle"));
    materialTitle->installEventFilter(this);
    materialHeaderLayout->addWidget(materialTitle);
    materialHeaderLayout->addStretch();
    auto* materialCloseButton = new QPushButton(QStringLiteral("×"), materialHeader_);
    materialCloseButton->setObjectName(QStringLiteral("WinCloseButton"));
    materialCloseButton->setToolTip(QStringLiteral("关闭"));
    materialCloseButton->setFocusPolicy(Qt::NoFocus);
    connect(materialCloseButton, &QPushButton::clicked, materialWindow_, &QWidget::hide);
    materialHeaderLayout->addWidget(materialCloseButton);
    materialStatusLabel_ = new QLabel(materialWindow_);
    bindSelector_ = new AddressComboBox(this);
    static_cast<AddressComboBox*>(bindSelector_)->onPopup = [this] { refreshBindAddresses(); };
    portSelector_ = new QComboBox(this);
    roomSelector_ = new QComboBox(this);
    populateListenSelectors();
    connect(bindSelector_->lineEdit(), &QLineEdit::returnPressed,
            this, &ServerWindow::applyListenSettings);
    connect(portSelector_->lineEdit(), &QLineEdit::returnPressed,
            this, &ServerWindow::applyListenSettings);
    for (RoomId roomId : roomIds_) {
        roomSelector_->addItem(QStringLiteral("房间 %1").arg(roomId),
                               QVariant::fromValue<qulonglong>(roomId));
    }
    connect(roomSelector_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &ServerWindow::selectRoom);

    // 播放模式：0=Follow（跟随），1=Sync-Lock（同步锁定）。仅房间空闲时可切换。
    modeSelector_ = new QComboBox(this);
    modeSelector_->addItem(QStringLiteral("同步锁定"), QVariant::fromValue<int>(1));
    modeSelector_->addItem(QStringLiteral("跟随"), QVariant::fromValue<int>(0));
    modeSelector_->setToolTip(
        QStringLiteral("房间播放模式：同步锁定 / 跟随（房间空闲时可切换）"));
    connect(modeSelector_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &ServerWindow::applyRoomMode);

    table_ = new QTableWidget(this);
    table_->setColumnCount(9);
    table_->setHorizontalHeaderLabels(
        {QStringLiteral("房间号"), QStringLiteral("角色"), QStringLiteral("Session Id"),
         QStringLiteral("名称"), QStringLiteral("MAC"), QStringLiteral("状态"),
         QStringLiteral("当前播放素材（位置/进度）"), QStringLiteral("音量 vol"),
         QStringLiteral("操作")});
    table_->horizontalHeader()->setStretchLastSection(false);
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(6, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(7, QHeaderView::Fixed);
    table_->horizontalHeader()->setSectionResizeMode(8, QHeaderView::Fixed);
    table_->setColumnWidth(7, 150);
    table_->setColumnWidth(8, 84);
    table_->verticalHeader()->setVisible(false);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionMode(QAbstractItemView::NoSelection);

    materialTable_ = new QTableWidget(materialWindow_);
    materialTable_->setColumnCount(4);
    materialTable_->setHorizontalHeaderLabels(
        {QStringLiteral("素材名称"), QStringLiteral("大小（字节）"),
         QStringLiteral("SHA-256"), QStringLiteral("状态")});
    materialTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    materialTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    materialTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    materialTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    materialTable_->verticalHeader()->setVisible(false);
    materialTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    materialTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    materialTable_->setSelectionBehavior(QAbstractItemView::SelectRows);

    auto* addButton = new QPushButton(QStringLiteral("添加素材..."), materialWindow_);
    addButton->setIcon(toolbarButtonIcon(QStringLiteral("plus")));
    connect(addButton, &QPushButton::clicked, this, &ServerWindow::addMaterials);

    auto* addFolderButton = new QPushButton(QStringLiteral("添加文件夹..."), materialWindow_);
    addFolderButton->setIcon(toolbarButtonIcon(QStringLiteral("folder")));
    connect(addFolderButton, &QPushButton::clicked,
            this, &ServerWindow::addMaterialsFromFolder);

    auto* addUsbButton = new QPushButton(QStringLiteral("添加U盘素材"), materialWindow_);
    addUsbButton->setIcon(toolbarButtonIcon(QStringLiteral("usb")));
    connect(addUsbButton, &QPushButton::clicked, this, &ServerWindow::addUsbMaterials);

    auto* rescanButton = new QPushButton(QStringLiteral("重新扫描本地素材库"), materialWindow_);
    rescanButton->setIcon(toolbarButtonIcon(QStringLiteral("refresh")));
    connect(rescanButton, &QPushButton::clicked, this, [this] {
        host_.rescanMaterials();
        refreshView();
    });

    deleteMaterialButton_ = new QPushButton(QStringLiteral("删除选中素材"), materialWindow_);
    deleteMaterialButton_->setIcon(toolbarButtonIcon(QStringLiteral("trash")));
    deleteMaterialButton_->setEnabled(false);
    connect(deleteMaterialButton_, &QPushButton::clicked,
            this, &ServerWindow::deleteSelectedMaterial);
    connect(materialTable_, &QTableWidget::itemSelectionChanged,
            this, &ServerWindow::updateDeleteMaterialButton);

    auto* logButton = new QPushButton(QStringLiteral("日志中心"), this);
    logButton->setIcon(toolbarButtonIcon(QStringLiteral("doc")));
    connect(logButton, &QPushButton::clicked, this, &ServerWindow::openLogCenter);

    logToggleButton_ = new QPushButton(QStringLiteral("日志"), this);
    logToggleButton_->setIcon(toolbarButtonIcon(QStringLiteral("list")));
    connect(logToggleButton_, &QPushButton::clicked, this, &ServerWindow::toggleLogPanel);

    auto* materialWindowButton = new QPushButton(QStringLiteral("素材库"), this);
    materialWindowButton->setIcon(toolbarButtonIcon(QStringLiteral("folder")));
    connect(materialWindowButton, &QPushButton::clicked, this, &ServerWindow::openMaterialWindow);

    auto* deviceManagerButton = new QPushButton(QStringLiteral("设备管理"), this);
    deviceManagerButton->setIcon(toolbarButtonIcon(QStringLiteral("list")));
    connect(deviceManagerButton, &QPushButton::clicked, this,
            &ServerWindow::openDeviceManager);

    auto* applyListenButton = new QPushButton(QStringLiteral("应用监听"), this);
    applyListenButton->setIcon(toolbarButtonIcon(QStringLiteral("signal")));
    connect(applyListenButton, &QPushButton::clicked, this, &ServerWindow::applyListenSettings);

    manualStartButton_ = new QPushButton(QStringLiteral("手动起播"), this);
    manualStartButton_->setToolTip(
        QStringLiteral("主播手动起播：需有素材、全员已回执；可早于首窗/轮间窗口"));
    connect(manualStartButton_, &QPushButton::clicked,
            this, &ServerWindow::manualStartSelectedRoom);

    logView_ = new QPlainTextEdit(this);
    logView_->setObjectName(QStringLiteral("LogView"));
    logView_->setReadOnly(true);
    logView_->setMaximumBlockCount(500);
    logView_->setMaximumHeight(180);
    // 日志默认隐藏：展开/收起由顶栏按钮控制，不占主界面空间。
    logView_->hide();
    connect(&log::Manager::instance(), &log::Manager::recordAdded, this,
            [this](const log::Record& record) {
                logView_->appendPlainText(
                    QStringLiteral("%1 [%2] [%3] %4")
                        .arg(QDateTime::fromMSecsSinceEpoch(record.timestampMs)
                                 .toString(QStringLiteral("HH:mm:ss.zzz")),
                             log::levelName(record.level), record.module, record.message));
            });

    auto* listenRow = new QHBoxLayout();
    listenRow->addWidget(new QLabel(QStringLiteral("监听地址:"), this));
    listenRow->addWidget(bindSelector_);
    listenRow->addWidget(new QLabel(QStringLiteral("端口:"), this));
    listenRow->addWidget(portSelector_);
    listenRow->addWidget(applyListenButton);
    listenRow->addWidget(manualStartButton_);
    listenRow->addStretch(1);
    listenRow->addWidget(materialWindowButton);
    listenRow->addWidget(deviceManagerButton);
    listenRow->addWidget(logToggleButton_);
    listenRow->addWidget(logButton);

    // 素材库子窗口内部布局：状态行 + 操作按钮 + 素材表。
    auto* materialButtons = new QHBoxLayout();
    materialButtons->addWidget(addButton);
    materialButtons->addWidget(addFolderButton);
    materialButtons->addWidget(addUsbButton);
    materialButtons->addWidget(rescanButton);
    materialButtons->addWidget(deleteMaterialButton_);
    materialButtons->addStretch();
    auto* materialLayout = new QVBoxLayout(materialWindow_);
    materialLayout->setContentsMargins(0, 0, 0, 0);
    materialLayout->setSpacing(0);
    materialLayout->addWidget(materialHeader_);
    auto* materialPage = new QWidget(materialWindow_);
    auto* materialPageLayout = new QVBoxLayout(materialPage);
    materialPageLayout->setContentsMargins(0, 0, 0, 0);
    materialPageLayout->setSpacing(8);
    materialPageLayout->addWidget(materialStatusLabel_);
    materialPageLayout->addLayout(materialButtons);
    materialPageLayout->addWidget(materialTable_, 1);

    const QString lightingDir =
        QDir(bootstrapView.materialDir).filePath(QStringLiteral("lighting"));
    lightingController_ =
        std::make_unique<lighting_ui::LightingStudioController>(lightingDir);
    lightingController_->load();
    connect(lightingController_.get(), &lighting_ui::LightingStudioController::libraryChanged,
            this, [this] { rebuildLightingLibrary(); });
    refreshLightingMaterials();

    lightingPage_ = new lighting_ui::AssetLibraryPage(*lightingController_, materialWindow_);
    recordPage_ = new lighting_ui::RecordPage(lightingDir, materialWindow_);
    materialTabs_ = new QTabWidget(materialWindow_);
    materialTabs_->addTab(materialPage, QStringLiteral("素材"));
    materialTabs_->addTab(lightingPage_, QStringLiteral("灯光库"));
    materialTabs_->addTab(recordPage_, QStringLiteral("录制"));
    connect(materialTabs_, &QTabWidget::currentChanged, this,
            [this](int index) {
                if (index == 1) {
                    refreshLightingMaterials();
                }
            });

    connect(lightingPage_, &lighting_ui::AssetLibraryPage::recordRequested, this, [this] {
        if (materialTabs_ != nullptr) {
            materialTabs_->setCurrentWidget(recordPage_);
        }
    });
    connect(recordPage_, &lighting_ui::RecordPage::recordingSaved, this,
            [this](const QString& filePath, qint64 timecodeOffsetUs) {
                const QString fileName = QFileInfo(filePath).fileName();
                // 录制完成后用本次加载的视频素材自动建立关联；
                // 视频不在素材库目录、或文件已有/素材已被占用时只记录日志，仍可手动关联。
                refreshLightingMaterials();
                if (lightingController_ != nullptr && recordPage_ != nullptr) {
                    const QString videoPath = recordPage_->videoPath();
                    const QString videoName = QFileInfo(videoPath).fileName();
                    const QString materialRoot =
                        QDir(host_.view().materialDir).absolutePath() + QLatin1Char('/');
                    const bool inLibrary =
                        QFileInfo(videoPath).absoluteFilePath()
                            .startsWith(materialRoot, Qt::CaseInsensitive);
                    if (!videoName.isEmpty() && inLibrary &&
                        lightingController_->associationForFile(fileName) == nullptr) {
                        const auto& options = lightingController_->materialOptions();
                        for (const lighting_ui::LightingMaterialOption& option : options) {
                            if (QString::compare(option.materialId, videoName,
                                                 Qt::CaseInsensitive) != 0) {
                                continue;
                            }
                            lighting_ui::LightingMaterialOption material = option;
                            material.mediaKind = QStringLiteral("video");
                            if (recordPage_->videoFrameRateX100() > 0) {
                                material.frameRateX100 = recordPage_->videoFrameRateX100();
                            }
                            QString name = fileName;
                            const int dot = name.lastIndexOf(QLatin1Char('.'));
                            if (dot > 0) {
                                name = name.left(dot);
                            }
                            const lighting::LightingEntryResult result =
                                lightingController_->associateFile(fileName, name, material,
                                                                   timecodeOffsetUs);
                            if (result.ok) {
                                appendLog(QStringLiteral("已自动关联录制文件：%1 → %2")
                                              .arg(fileName, videoName));
                            } else {
                                appendLog(QStringLiteral("自动关联失败：%1（%2）")
                                              .arg(fileName,
                                                   QString::fromStdString(result.detail)));
                            }
                            break;
                        }
                    }
                }
                if (lightingPage_ != nullptr) {
                    // 录制区间起播点先挂在该文件上，建立灯光条目时写入 timecodeOffsetUs。
                    lightingPage_->setPendingTimecodeOffset(fileName, timecodeOffsetUs);
                    lightingPage_->reload(fileName);
                }
                if (materialTabs_ != nullptr) {
                    materialTabs_->setCurrentWidget(lightingPage_);
                }
            });
    connect(lightingPage_, &lighting_ui::AssetLibraryPage::replayRequested, this,
            [this](const QString& filePath) {
                auto* dialog = new lighting_ui::ReplayDialog(*lightingController_, this);
                dialog->setAttribute(Qt::WA_DeleteOnClose, true);
                dialog->openAsset(filePath);
            });
    connect(lightingPage_, &lighting_ui::AssetLibraryPage::statusMessage,
            this, &ServerWindow::appendLog);
    connect(recordPage_, &lighting_ui::RecordPage::statusMessage,
            this, &ServerWindow::appendLog);

    auto* materialBody = new QVBoxLayout();
    materialBody->setContentsMargins(12, 10, 12, 10);
    materialBody->setSpacing(8);
    materialBody->addWidget(materialTabs_, 1);
    materialLayout->addLayout(materialBody, 1);
    materialLayout->addWidget(new QSizeGrip(materialWindow_), 0,
                              Qt::AlignBottom | Qt::AlignRight);

    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    outer->addWidget(header_);
    auto* body = new QVBoxLayout();
    body->setContentsMargins(14, 10, 14, 6);
    body->setSpacing(8);
    body->addLayout(listenRow);
    body->addWidget(table_, 1);
    body->addWidget(logView_);
    outer->addLayout(body, 1);

    // ---- 底部状态区：房间信息 + 监听状态 + 固定提示 + 日期时间 ----
    statusBar_ = new QWidget(this);
    statusBar_->setObjectName(QStringLiteral("StatusBar"));
    auto* statusOuter = new QVBoxLayout(statusBar_);
    statusOuter->setContentsMargins(12, 5, 4, 4);
    statusOuter->setSpacing(3);

    auto* roomRow = new QHBoxLayout();
    roomRow->setSpacing(10);
    auto* roomCaption = new QLabel(QStringLiteral("房间:"), statusBar_);
    roomRow->addWidget(roomCaption);
    roomRow->addWidget(roomSelector_);
    auto* modeCaption = new QLabel(QStringLiteral("模式:"), statusBar_);
    roomRow->addWidget(modeCaption);
    roomRow->addWidget(modeSelector_);
    roomRow->addWidget(roomLabel_, 1);
    statusOuter->addLayout(roomRow);

    auto* statusLayout = new QHBoxLayout();
    statusLayout->setSpacing(16);
    statusLayout->addWidget(listenerLabel_);
    auto* hintLabel =
        new QLabel(QStringLiteral("提示：分播端连接本机地址与端口即可同步播放"), statusBar_);
    hintLabel->setObjectName(QStringLiteral("StatusHint"));
    statusLayout->addWidget(hintLabel, 1);
    clockLabel_ = new QLabel(statusBar_);
    clockLabel_->setObjectName(QStringLiteral("StatusClock"));
    statusLayout->addWidget(clockLabel_);
    statusLayout->addWidget(new QSizeGrip(this), 0, Qt::AlignBottom | Qt::AlignRight);
    statusOuter->addLayout(statusLayout);
    outer->addWidget(statusBar_);

    auto updateClock = [this] {
        clockLabel_->setText(QLocale(QLocale::Chinese)
                                 .toString(QDateTime::currentDateTime(),
                                           QStringLiteral("yyyy-MM-dd dddd HH:mm:ss")));
    };
    updateClock();
    clockTimer_ = new QTimer(this);
    clockTimer_->setInterval(1000);
    connect(clockTimer_, &QTimer::timeout, this, updateClock);
    clockTimer_->start();

    timer_ = new QTimer(this);
    connect(timer_, &QTimer::timeout, this, &ServerWindow::tick);
    timer_->start(100);

    // 音量滑块防抖：停止拖动 150ms 后只下发一次。
    volumeDebounceTimer_ = new QTimer(this);
    volumeDebounceTimer_->setSingleShot(true);
    volumeDebounceTimer_->setInterval(150);
    connect(volumeDebounceTimer_, &QTimer::timeout, this, [this] {
        if (!volumeSendPending_) {
            return;
        }
        volumeSendPending_ = false;
        host_.setPortVolume(pendingVolumeRoom_, pendingVolumeRole_, pendingVolumeSessionId_,
                            pendingVolumeValue_, pendingVolumeMuted_);
        markVolumePending(pendingVolumeRoom_, pendingVolumeRole_,
                          pendingVolumeSessionId_, pendingVolumeValue_);
    });

    // 初次渲染：把核心已生效的监听参数同步到控件，再出第一帧视图。
    const servercore::ServerViewData initial = host_.view(selectedRoom_);
    syncListenSelectors(initial);
    refreshView();
    rebuildLightingLibrary();
}

ServerWindow::~ServerWindow()
{
    // 设备管理窗口不挂主窗口父子关系，需要显式释放，避免退出后仍持有 host_ 引用。
    delete deviceManagerWindow_;
    deviceManagerWindow_ = nullptr;
}

void ServerWindow::tick()
{
    refreshView();
}

void ServerWindow::refreshView()
{
    const servercore::ServerViewData view = host_.view(selectedRoom_);
    // 状态列/音量列/静音列从聚合根向下取值；开关关闭时回退旧视图。
    const model::SyncState state =
        syncStateJsonEnabled() ? host_.syncState() : model::SyncState{};

    listenerLabel_->setText(
        QStringLiteral("%1    连接: %2    加入: %3    拒绝: %4")
            .arg(listenerText(view))
            .arg(view.connectionCount)
            .arg(view.sessionCounts.joins)
            .arg(view.sessionCounts.joinRejected));

    const servercore::RoomView* roomPtr = findRoom(view, selectedRoom_);
    const servercore::RoomView fallback;
    const servercore::RoomView& room = roomPtr != nullptr ? *roomPtr : fallback;
    const auto readyCount = static_cast<int>(std::count_if(
        room.members.begin(), room.members.end(),
        [](const protocol::RoomMemberInfo& member) { return member.ready; }));
    const auto memberCount = static_cast<int>(room.members.size());
    roomLabel_->setText(
        QStringLiteral("Epoch: %1    Phase: %2    Playback: %3    Ready: %4/%5    素材: %6"
                       "    模式: %7    播放模式: %8")
            .arg(room.epoch)
            .arg(QString::fromUtf8(phaseName(room.phase)))
            .arg(room.playbackId)
            .arg(readyCount)
            .arg(memberCount)
            .arg(selectedMaterialText(view))
            .arg(room.syncStrictness == 0 ? QStringLiteral("跟随")
                                          : QStringLiteral("同步锁定"))
            .arg(playbackLoopName(room.playlistLoop)));
    {
        // 手动起播：仅 Follow、有素材、全员已回执、处于待起播阶段时可用。
        if (manualStartButton_ != nullptr) {
            const bool allReady = memberCount > 0 && readyCount == memberCount;
            manualStartButton_->setEnabled(
                room.syncStrictness == 0 && room.hasMaterial && allReady &&
                (room.phase == protocol::Phase::Preparing ||
                 room.phase == protocol::Phase::Scheduled));
        }
        // 下拉框跟随服务端实际状态；仅空闲阶段允许切换，避免中途切路径。
        const QSignalBlocker blocker(modeSelector_);
        const int modeIndex =
            modeSelector_->findData(QVariant::fromValue<int>(room.syncStrictness == 0 ? 0 : 1));
        if (modeIndex >= 0) {
            modeSelector_->setCurrentIndex(modeIndex);
        }
        modeSelector_->setEnabled(room.phase == protocol::Phase::Idle);
    }

    // 房间列表 = 配置房间 + 服务端已创建房间（默认运行期不再新建）。
    for (const RoomId roomId : view.roomIds) {
        if (roomSelector_->findData(QVariant::fromValue<qulonglong>(roomId)) < 0) {
            roomSelector_->addItem(QStringLiteral("房间 %1").arg(roomId),
                                   QVariant::fromValue<qulonglong>(roomId));
        }
    }
    // 房间下拉直接带出播放模式与循环模式，避免只在下方面板可见。
    for (const servercore::RoomView& roomView : view.rooms) {
        const int index =
            roomSelector_->findData(QVariant::fromValue<qulonglong>(roomView.roomId));
        if (index < 0) {
            continue;
        }
        roomSelector_->setItemText(
            index,
            QStringLiteral("房间 %1 · %2 · %3")
                .arg(roomView.roomId)
                .arg(roomView.syncStrictness == 0 ? QStringLiteral("跟随")
                                                  : QStringLiteral("同步锁定"))
                .arg(playbackLoopName(roomView.playlistLoop)));
    }

    QHash<RoomId, QString> liveByRoom;
    for (const servercore::RoomView& roomView : view.rooms) {
        liveByRoom.insert(roomView.roomId, playbackCellText(view, roomView));
    }

    table_->setRowCount(static_cast<int>(view.sessions.size()));

    // 音量列控件按行身份缓存：只有行顺序/成员变化时才重建，避免 100ms 刷新打断拖动。
    std::vector<SessionRowKey> keys;
    keys.reserve(view.sessions.size());
    for (const servercore::SessionView& session : view.sessions) {
        keys.push_back(SessionRowKey{session.roomId, session.role, session.sessionId,
                                     session.online});
    }
    bool rebuildVolume = keys.size() != volumeRowKeys_.size();
    if (!rebuildVolume) {
        for (std::size_t index = 0; index < keys.size(); ++index) {
            if (!(keys[index] == volumeRowKeys_[index])) {
                rebuildVolume = true;
                break;
            }
        }
    }
    if (rebuildVolume) {
        for (int index = 0; index < table_->rowCount(); ++index) {
            table_->setCellWidget(index, 7, nullptr);
            table_->setCellWidget(index, 8, nullptr);
        }
        volumeRowKeys_ = std::move(keys);
    }

    bool anyVolumeSupported = false;
    for (int index = 0; index < static_cast<int>(view.sessions.size()); ++index) {
        const servercore::SessionView& data = view.sessions[static_cast<std::size_t>(index)];
        const model::RoomState* roomState = findRoomState(state, data.roomId);
        const model::PlayerState* player =
            roomState != nullptr ? findPlayer(*roomState, data.sessionId) : nullptr;
        model::AudioState audio;
        if (player != nullptr) {
            audio = player->audio;
        } else {
            // 聚合快照缺失该会话时回退旧视图，避免刷新瞬间闪断。
            audio.volume = static_cast<std::uint8_t>(std::clamp(data.volume, 0, 100));
            audio.muted = data.muted;
            audio.known = data.volumeKnown;
            audio.supported = data.volumeSupported;
        }
        const bool online = player != nullptr ? player->online : data.online;
        const QStringList cells{
            QString::number(data.roomId),
            roleName(data.role),
            QString::fromStdString(protocol::guidToHex(data.sessionId)),
            data.name,
            data.mac,
            online ? QStringLiteral("在线") : QStringLiteral("离线"),
            liveByRoom.value(data.roomId)};
        for (int column = 0; column < cells.size(); ++column) {
            setCell(table_, index, column, cells[column]);
        }
        updateVolumeCell(index, data.roomId, data.role, data.sessionId, online, audio);
        updateKickCell(index, data.roomId, data);
        anyVolumeSupported = anyVolumeSupported || audio.supported;
    }
    // 房间内所有会话都不支持该特性时整列隐藏（旧版本服务端/客户端混合部署）。
    table_->setColumnHidden(7, !anyVolumeSupported);

    refreshMaterialsTable(view);
}

void ServerWindow::updateVolumeCell(int row, RoomId roomId, Role role,
                                    protocol::Guid sessionId, bool online,
                                    const model::AudioState& audio)
{
    QWidget* host = table_->cellWidget(row, 7);
    QSlider* slider = host != nullptr ? host->findChild<QSlider*>() : nullptr;
    QLabel* valueLabel = host != nullptr ? host->findChild<QLabel*>() : nullptr;
    QPushButton* muteButton = host != nullptr
        ? host->findChild<QPushButton*>(QStringLiteral("spMuteButton"))
        : nullptr;
    if (host == nullptr || slider == nullptr || valueLabel == nullptr ||
        muteButton == nullptr) {
        host = new QWidget(table_);
        auto* layout = new QHBoxLayout(host);
        layout->setContentsMargins(6, 0, 6, 0);
        layout->setSpacing(6);
        slider = new QSlider(Qt::Horizontal, host);
        slider->setRange(0, 100);
        slider->setSingleStep(1);
        slider->setPageStep(5);
        // 音量未知时不要停在 0，默认显示中性值 100。
        slider->setValue(100);
        valueLabel = new QLabel(QStringLiteral("—"), host);
        valueLabel->setMinimumWidth(28);
        valueLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        layout->addWidget(slider, 1);
        layout->addWidget(valueLabel);
        muteButton = new QPushButton(QStringLiteral("静音"), host);
        muteButton->setObjectName(QStringLiteral("spMuteButton"));
        muteButton->setFocusPolicy(Qt::NoFocus);
        muteButton->setFixedWidth(72);
        layout->addWidget(muteButton);
        table_->setCellWidget(row, 7, host);

        // 拖动中只更新数值标签；停止 150ms（防抖）或松手才真正下发。
        connect(slider, &QSlider::valueChanged, this, [this, slider, valueLabel](int value) {
            valueLabel->setText(QString::number(value));
            pendingVolumeRoom_ = slider->property("spRoom").toULongLong();
            pendingVolumeRole_ = static_cast<Role>(slider->property("spRole").toInt());
            protocol::Guid pendingGuid{};
            protocol::guidFromHex(
                slider->property("spSession").toString().toStdString(), pendingGuid);
            pendingVolumeSessionId_ = pendingGuid;
            pendingVolumeMuted_ = slider->property("spMuted").toBool();
            pendingVolumeValue_ = value;
            volumeSendPending_ = true;
            if (volumeDebounceTimer_ != nullptr) {
                volumeDebounceTimer_->start();
            }
        });
        connect(slider, &QSlider::sliderReleased, this, [this, slider] {
            if (volumeDebounceTimer_ != nullptr) {
                volumeDebounceTimer_->stop();
            }
            volumeSendPending_ = false;
            protocol::Guid sliderSession{};
            protocol::guidFromHex(
                slider->property("spSession").toString().toStdString(), sliderSession);
            const protocol::RoomId roomId =
                slider->property("spRoom").toULongLong();
            const Role role =
                static_cast<Role>(slider->property("spRole").toInt());
            const int value = slider->value();
            host_.setPortVolume(roomId, role, sliderSession, value,
                                slider->property("spMuted").toBool());
            markVolumePending(roomId, role, sliderSession, value);
        });
        // 静音键：在音量值不变的前提下切换静音，立即下发并由回传刷新文本。
        connect(muteButton, &QPushButton::clicked, this, [this, slider, muteButton] {
            protocol::Guid muteSession{};
            protocol::guidFromHex(
                slider->property("spSession").toString().toStdString(), muteSession);
            const protocol::RoomId roomId =
                slider->property("spRoom").toULongLong();
            const Role role =
                static_cast<Role>(slider->property("spRole").toInt());
            const bool muted = !slider->property("spMuted").toBool();
            slider->setProperty("spMuted", muted);
            muteButton->setText(muted ? QStringLiteral("取消静音")
                                      : QStringLiteral("静音"));
            host_.setPortVolume(roomId, role, muteSession, slider->value(), muted);
            markVolumePending(roomId, role, muteSession, slider->value());
        });
    }

    slider->setProperty("spRoom", QVariant::fromValue<qulonglong>(roomId));
    slider->setProperty("spRole", static_cast<int>(role));
    slider->setProperty("spSession",
                        QString::fromStdString(protocol::guidToHex(sessionId)));

    const bool enabled = online && audio.supported;
    slider->setEnabled(enabled);
    muteButton->setEnabled(enabled);
    // 刚下发静音、尚未收到回执时保留本地状态，避免按钮/属性被旧视图弹回。
    {
        const QString key = volumeKeyFor(roomId, role, sessionId);
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        const bool awaitingReport = !volumePendingKey_.isEmpty() &&
            volumePendingKey_ == key && nowMs < volumePendingUntilMs_;
        if (!awaitingReport) {
            slider->setProperty("spMuted", audio.muted);
        }
    }
    muteButton->setText(slider->property("spMuted").toBool()
                            ? QStringLiteral("取消静音")
                            : QStringLiteral("静音"));
    // 拖动中不覆盖用户正在调整的值（服务端回传会晚一步到达）。
    if (!slider->isSliderDown()) {
        const QString key = volumeKeyFor(roomId, role, sessionId);
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        const bool awaitingReport = !volumePendingKey_.isEmpty() &&
            volumePendingKey_ == key && nowMs < volumePendingUntilMs_;
        if (awaitingReport && audio.known && audio.volume != volumePendingValue_) {
            // 用户刚拖到的新值还没回执：保留滑块位置，等回执或超时后再同步。
        } else {
            if (awaitingReport) {
                volumePendingKey_.clear();
            }
            const QSignalBlocker blocker(slider);
            // 音量未知时保持当前位置（初始 100），不要误显示为 0。
            if (audio.known) {
                slider->setValue(audio.volume);
            }
            valueLabel->setText(enabled && audio.known
                                    ? QString::number(audio.volume)
                                    : QStringLiteral("—"));
        }
    }
}

void ServerWindow::markVolumePending(protocol::RoomId roomId, protocol::Role role,
                                     const protocol::Guid& sessionId, int value)
{
    volumePendingKey_ = volumeKeyFor(roomId, role, sessionId);
    volumePendingValue_ = value;
    volumePendingUntilMs_ = QDateTime::currentMSecsSinceEpoch() + 1500;
}

QString ServerWindow::volumeKeyFor(protocol::RoomId roomId, protocol::Role role,
                                   const protocol::Guid& sessionId)
{
    return QStringLiteral("%1|%2|%3")
        .arg(roomId)
        .arg(static_cast<int>(role))
        .arg(QString::fromStdString(protocol::guidToHex(sessionId)));
}

void ServerWindow::updateKickCell(int row, RoomId roomId,
                                  const servercore::SessionView& info)
{
    QWidget* host = table_->cellWidget(row, 8);
    QPushButton* button = host != nullptr ? host->findChild<QPushButton*>() : nullptr;
    if (host == nullptr || button == nullptr) {
        host = new QWidget(table_);
        auto* layout = new QHBoxLayout(host);
        layout->setContentsMargins(4, 0, 4, 0);
        layout->setSpacing(4);
        button = new QPushButton(QStringLiteral("踢出"), host);
        button->setToolTip(QStringLiteral("将该端移出房间；被踢端 3 秒后重连但不会自动回房"));
        button->setFocusPolicy(Qt::NoFocus);
        layout->addWidget(button);
        table_->setCellWidget(row, 8, host);

        connect(button, &QPushButton::clicked, this, [this, button] {
            const auto targetRoom =
                static_cast<RoomId>(button->property("spRoom").toULongLong());
            const auto targetRole = static_cast<Role>(button->property("spRole").toInt());
            protocol::Guid targetSession{};
            protocol::guidFromHex(
                button->property("spSession").toString().toStdString(), targetSession);
            const QString targetName = button->property("spName").toString();
            const QString roleText = roleName(targetRole);
            const auto answer = QMessageBox::question(
                this, QStringLiteral("踢出房间"),
                QStringLiteral("确定将房间 %1 的%2「%3」踢出吗？\n\n"
                               "被踢出的端不会退出程序，3 秒后自动重连服务器，"
                               "但会停在“已连接、未进房”，需由主播重新进房。")
                    .arg(targetRoom)
                    .arg(roleText, targetName));
            if (answer != QMessageBox::Yes) {
                return;
            }
            if (!host_.kickSession(targetRoom, targetRole, targetSession)) {
                QMessageBox::warning(
                    this, QStringLiteral("踢出房间"),
                    QStringLiteral("房间 %1 的该会话已不在线，无需踢出。").arg(targetRoom));
            }
            refreshView();
        });
    }

    button->setProperty("spRoom", QVariant::fromValue<qulonglong>(roomId));
    button->setProperty("spRole", static_cast<int>(info.role));
    button->setProperty("spSession",
                        QString::fromStdString(protocol::guidToHex(info.sessionId)));
    button->setProperty("spName", info.name);
    button->setEnabled(info.online);
}

void ServerWindow::refreshMaterialsTable(const servercore::ServerViewData& view)
{
    materialStatusLabel_->setText(
        QStringLiteral("本地素材库：%1    素材：%2 项    修订：%3")
            .arg(view.materialDir)
            .arg(view.materials.size())
            .arg(view.materialRevision));
    materialTable_->setRowCount(static_cast<int>(view.materials.size()));
    for (int row = 0; row < static_cast<int>(view.materials.size()); ++row) {
        const servercore::MaterialView& entry = view.materials[static_cast<std::size_t>(row)];
        setCell(materialTable_, row, 0, entry.materialId);
        setCell(materialTable_, row, 1, QString::number(entry.sizeBytes));
        setCell(materialTable_, row, 2, entry.sha256);
        setCell(materialTable_, row, 3,
                entry.inUse ? QStringLiteral("使用中") : QStringLiteral("可删除"));
    }
    updateDeleteMaterialButton();
}

void ServerWindow::updateDeleteMaterialButton()
{
    if (deleteMaterialButton_ == nullptr) {
        return;
    }
    const int row = materialTable_->currentRow();
    bool removable = row >= 0;
    if (removable) {
        const QTableWidgetItem* statusItem = materialTable_->item(row, 3);
        removable = statusItem == nullptr || statusItem->text() != QStringLiteral("使用中");
    }
    deleteMaterialButton_->setEnabled(removable);
    if (removable) {
        deleteMaterialButton_->setToolTip(QStringLiteral("删除选中的素材"));
    } else if (row < 0) {
        deleteMaterialButton_->setToolTip(QStringLiteral("请先在素材表中选择一行"));
    } else {
        deleteMaterialButton_->setToolTip(
            QStringLiteral("素材正在被房间使用，停止播放或分播离开后可删除"));
    }
}

void ServerWindow::deleteSelectedMaterial()
{
    const int row = materialTable_->currentRow();
    if (row < 0) {
        return;
    }
    QTableWidgetItem* nameItem = materialTable_->item(row, 0);
    QTableWidgetItem* hashItem = materialTable_->item(row, 2);
    if (hashItem == nullptr) {
        return;
    }
    const QString name = nameItem != nullptr ? nameItem->text()
                                             : hashItem->text().left(12);
    if (QMessageBox::question(
            this, QStringLiteral("删除素材"),
            QStringLiteral("确定删除素材「%1」？\n将同时删除服务端文件与素材清单记录，"
                           "主播/分播会同步下架该素材并清理本地缓存。")
                .arg(name))
        != QMessageBox::Yes) {
        return;
    }
    const servercore::CommandResult result = host_.deleteMaterial(hashItem->text());
    appendLog(result.ok ? QStringLiteral("已删除素材：%1").arg(name)
                        : QStringLiteral("删除素材失败：%1（%2）").arg(name, result.detail));
    refreshView();
}

void ServerWindow::selectRoom(int index)
{
    if (index < 0) {
        return;
    }
    const qulonglong value = roomSelector_->itemData(index).toULongLong();
    if (value == 0) {
        return;
    }
    selectedRoom_ = static_cast<RoomId>(value);
    refreshView();
}

void ServerWindow::manualStartSelectedRoom()
{
    const servercore::CommandResult result = host_.manualStart(selectedRoom_);
    appendLog(result.ok
                  ? QStringLiteral("房间 %1 已手动起播").arg(selectedRoom_)
                  : QStringLiteral("房间 %1 手动起播失败：%2").arg(selectedRoom_).arg(result.detail));
    refreshView();
}

void ServerWindow::applyRoomMode()
{
    if (modeSelector_ == nullptr || modeSelector_->currentIndex() < 0) {
        return;
    }
    const std::uint8_t target =
        static_cast<std::uint8_t>(modeSelector_->itemData(modeSelector_->currentIndex()).toInt());
    const servercore::CommandResult result = host_.setRoomMode(selectedRoom_, target);
    if (!result.ok) {
        QMessageBox::warning(
            this, QStringLiteral("SyncPlayer 服务端"),
            QStringLiteral("无法切换房间 %1 的播放模式：%2\n请先停止播放，待房间空闲后再切换。")
                .arg(selectedRoom_)
                .arg(result.detail));
    }
    refreshView();
}

void ServerWindow::populateListenSelectors()
{
    bindSelector_->setEditable(true);
    bindSelector_->setInsertPolicy(QComboBox::NoInsert);
    bindSelector_->setMinimumWidth(180);
    bindSelector_->setToolTip(QStringLiteral("列出本机所有 IPv4 地址，也可直接输入其他地址"));
    refreshBindAddresses();

    portSelector_->setEditable(true);
    portSelector_->setInsertPolicy(QComboBox::NoInsert);
    portSelector_->setValidator(new QIntValidator(1, 65535, portSelector_));
    portSelector_->setMinimumWidth(90);
    portSelector_->setToolTip(QStringLiteral("端口范围 1-65535，应用后立即重新监听"));
    portSelector_->addItem(QStringLiteral("19100"));
    portSelector_->addItem(QStringLiteral("9100"));
    portSelector_->setCurrentText(QString::number(host_.view().controlPort));
}

void ServerWindow::refreshBindAddresses()
{
    if (bindSelector_ == nullptr) {
        return;
    }
    const QString current = bindSelector_->currentText().trimmed();

    // 地址 → 网卡名：多网卡（有线/无线/虚拟网卡）时便于识别该选哪个。
    QHash<QString, QString> adapterNames;
    for (const QNetworkInterface& iface : QNetworkInterface::allInterfaces()) {
        for (const QNetworkAddressEntry& entry : iface.addressEntries()) {
            if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol) {
                adapterNames.insert(entry.ip().toString(), iface.humanReadableName());
            }
        }
    }

    QStringList addresses;
    for (const QHostAddress& address : QNetworkInterface::allAddresses()) {
        if (address.protocol() != QAbstractSocket::IPv4Protocol) {
            continue;
        }
        const QString text = address.toString();
        if (text.isEmpty() || text == QLatin1String("0.0.0.0") || addresses.contains(text)) {
            continue;
        }
        addresses.append(text);
    }
    std::sort(addresses.begin(), addresses.end());

    const QSignalBlocker blocker(bindSelector_);
    bindSelector_->clear();
    bindSelector_->addItem(QStringLiteral("0.0.0.0"));
    bindSelector_->setItemData(0, QStringLiteral("监听所有 IPv4 网卡"), Qt::ToolTipRole);
    for (const QString& text : addresses) {
        const QString adapter = adapterNames.value(text);
        QString tip;
        if (text.startsWith(QLatin1String("127."))) {
            tip = QStringLiteral("仅本机回环");
        } else if (!adapter.isEmpty()) {
            tip = QStringLiteral("网卡：%1").arg(adapter);
        } else {
            tip = QStringLiteral("本机地址");
        }
        bindSelector_->addItem(text);
        bindSelector_->setItemData(bindSelector_->count() - 1, tip, Qt::ToolTipRole);
    }

    const QString target = current.isEmpty() ? QStringLiteral("0.0.0.0") : current;
    const int index = bindSelector_->findText(target);
    if (index >= 0) {
        bindSelector_->setCurrentIndex(index);
    } else {
        // 配置文件里的固定地址可能未分配给当前网卡，仍保留可编辑文本。
        bindSelector_->setEditText(target);
    }
}

void ServerWindow::syncListenSelectors(const servercore::ServerViewData& view)
{
    if (portSelector_ != nullptr &&
        portSelector_->currentText().trimmed() != QString::number(view.controlPort)) {
        portSelector_->setCurrentText(QString::number(view.controlPort));
    }
    if (bindSelector_ == nullptr || bindSelector_->hasFocus()) {
        return;
    }
    const QString target =
        view.bindAddress.isEmpty() ? QStringLiteral("0.0.0.0") : view.bindAddress;
    if (bindSelector_->currentText().trimmed() == target) {
        return;
    }
    const int index = bindSelector_->findText(target);
    if (index >= 0) {
        bindSelector_->setCurrentIndex(index);
    } else {
        bindSelector_->setEditText(target);
    }
}

void ServerWindow::applyListenSettings()
{
    const QString addressText = bindSelector_->currentText().trimmed();
    QHostAddress address(QHostAddress::AnyIPv4);
    if (!addressText.isEmpty() && addressText != QStringLiteral("0.0.0.0")) {
        if (!address.setAddress(addressText)) {
            appendLog(QStringLiteral("无效监听地址：%1").arg(addressText));
            return;
        }
    }

    bool portOk = false;
    const int port = portSelector_->currentText().trimmed().toInt(&portOk);
    if (!portOk || port < 1 || port > 65535) {
        appendLog(QStringLiteral("无效监听端口：%1")
                      .arg(portSelector_->currentText().trimmed()));
        return;
    }

    // AnyIPv4 归一化为空，表示监听所有网卡；其他地址按规范化文本保存。
    const QString normalized =
        address.protocol() == QAbstractSocket::IPv4Protocol && address.toIPv4Address() == 0
            ? QString()
            : address.toString();
    const servercore::CommandResult result =
        host_.relisten(normalized, static_cast<quint16>(port));
    if (!result.ok && !result.detail.isEmpty()) {
        appendLog(result.detail);
    }
    syncListenSelectors(host_.view(selectedRoom_));
    refreshView();
}

QString ServerWindow::selectedMaterialText(const servercore::ServerViewData& view) const
{
    const servercore::RoomView* room = findRoom(view, selectedRoom_);
    if (room == nullptr || room->materialId.isEmpty()) {
        return QStringLiteral("-");
    }
    if (room->materialSizeBytes < 0) {
        return room->materialId;
    }
    return QStringLiteral("%1（%2 字节）").arg(room->materialId).arg(room->materialSizeBytes);
}

QString ServerWindow::listenerText(const servercore::ServerViewData& view) const
{
    QString text;
    if (!view.bindAddress.isEmpty()) {
        QHostAddress parsed;
        const bool ipv6 = parsed.setAddress(view.bindAddress) &&
            parsed.protocol() == QAbstractSocket::IPv6Protocol;
        const QString display = ipv6 ? QStringLiteral("[%1]").arg(view.bindAddress)
                                     : view.bindAddress;
        text = QStringLiteral("监听: %1:%2").arg(display).arg(view.controlPort);
    } else {
        // 监听全部网卡时不再列出本机 IP：正常只有一条局域网地址，列出反而杂乱。
        text = QStringLiteral("监听: 0.0.0.0:%1").arg(view.controlPort);
    }
    if (view.backupPort != 0) {
        text += QStringLiteral(" / %1").arg(view.backupPort);
    }
    return text;
}

void ServerWindow::appendLog(const QString& text)
{
    log::write(log::Level::Info, QStringLiteral("Server"), text);
}

void ServerWindow::openLogCenter()
{
    log::LogWindow::open(this);
}

void ServerWindow::openMaterialWindow()
{
    if (materialWindow_ == nullptr) {
        return;
    }
    // 素材库是主窗口的模态子窗口：打开期间主界面不可操作/关闭，
    // 避免切换房间、导入素材时主窗口状态被并发修改。
    materialWindow_->setWindowModality(Qt::WindowModal);
    materialWindow_->show();
    materialWindow_->raise();
    materialWindow_->activateWindow();
}

void ServerWindow::openDeviceManager()
{
    // 设备管理是独立顶层窗口（非模态），不影响主界面操作。
    // 不挂主窗口父子关系：无边框主窗口下，带 parent 的顶层窗口会变成 owner 子窗口，
    // 部分 Windows 环境会出现“窗口已创建但不绘制/看不到”的问题。
    if (deviceManagerWindow_ == nullptr) {
        deviceManagerWindow_ = new DeviceManagerWindow(host_);
        deviceManagerWindow_->setAttribute(Qt::WA_DeleteOnClose, false);
    }
    deviceManagerWindow_->showNormal();
    deviceManagerWindow_->raise();
    deviceManagerWindow_->activateWindow();
}

void ServerWindow::toggleLogPanel()
{
    if (logView_ == nullptr) {
        return;
    }
    logVisible_ = !logVisible_;
    logView_->setVisible(logVisible_);
    if (logToggleButton_ != nullptr) {
        logToggleButton_->setText(logVisible_ ? QStringLiteral("隐藏日志")
                                              : QStringLiteral("日志"));
    }
}

void ServerWindow::toggleMaximized()
{
    if (isMaximized()) {
        showNormal();
    } else {
        showMaximized();
    }
}

void ServerWindow::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    // 无边框窗口用圆角遮罩裁出四角；最大化/全屏铺满屏幕时不需要圆角。
    if (isMaximized() || isFullScreen()) {
        clearMask();
        return;
    }
    QPainterPath path;
    path.addRoundedRect(QRectF(0, 0, width(), height()), 10, 10);
    setMask(QRegion(path.toFillPolygon().toPolygon()));
}

bool ServerWindow::eventFilter(QObject* watched, QEvent* event)
{
    // 素材库子窗口同样是无边框窗口：尺寸变化时重算圆角遮罩。
    if (watched == materialWindow_) {
        if (event->type() == QEvent::Resize && materialWindow_ != nullptr) {
            QPainterPath path;
            path.addRoundedRect(
                QRectF(0, 0, materialWindow_->width(), materialWindow_->height()), 8, 8);
            materialWindow_->setMask(QRegion(path.toFillPolygon().toPolygon()));
        }
        return QWidget::eventFilter(watched, event);
    }

    // 自绘顶栏：按下拖动窗口，双击切换最大化。主窗口与素材库子窗口共用这套逻辑。
    QWidget* dragTarget = nullptr;
    if (watched == header_) {
        dragTarget = this;
    } else if (watched == materialHeader_) {
        dragTarget = materialWindow_;
    }
    if (dragTarget != nullptr) {
        switch (event->type()) {
        case QEvent::MouseButtonPress: {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (mouse->button() == Qt::LeftButton) {
                dragging_ = true;
                dragOffset_ = mouse->globalPos() - dragTarget->frameGeometry().topLeft();
                return true;
            }
            break;
        }
        case QEvent::MouseMove: {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (dragging_ && (mouse->buttons() & Qt::LeftButton) != 0) {
                dragTarget->move(mouse->globalPos() - dragOffset_);
                return true;
            }
            break;
        }
        case QEvent::MouseButtonRelease:
            dragging_ = false;
            break;
        case QEvent::MouseButtonDblClick:
            if (dragTarget == this) {
                toggleMaximized();
            }
            return true;
        default:
            break;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void ServerWindow::addMaterials()
{
    const QStringList paths = QFileDialog::getOpenFileNames(
        this, QStringLiteral("添加素材到服务器素材库"), QDir::currentPath(),
        QStringLiteral("媒体文件 (*.mp4 *.mkv *.mov *.avi *.mp3 *.wav *.jpg *.jpeg *.png);;"
                       "所有文件 (*)"));
    if (!paths.isEmpty()) {
        host_.startMaterialImport(paths);
    }
}

void ServerWindow::addMaterialsFromFolder()
{
    const QString directory = QFileDialog::getExistingDirectory(
        this, QStringLiteral("添加素材文件夹到服务器素材库"), QDir::currentPath());
    if (!directory.isEmpty()) {
        host_.startMaterialImport(QStringList{directory});
    }
}

void ServerWindow::addUsbMaterials()
{
    host_.addUsbMaterials();
}

void ServerWindow::refreshLightingMaterials()
{
    if (lightingController_ == nullptr) {
        return;
    }
    QVector<lighting_ui::LightingMaterialOption> materialOptions;
    for (const servercore::MaterialView& material : host_.materialSnapshot()) {
        lighting_ui::LightingMaterialOption option;
        option.materialId = material.materialId;
        option.materialHash = material.sha256;
        option.displayName = option.materialId;
        const QString lower = option.materialId.toLower();
        const bool audio = lower.endsWith(QStringLiteral(".mp3")) ||
            lower.endsWith(QStringLiteral(".wav")) ||
            lower.endsWith(QStringLiteral(".flac")) ||
            lower.endsWith(QStringLiteral(".aac")) ||
            lower.endsWith(QStringLiteral(".m4a"));
        option.mediaKind = audio ? QStringLiteral("audio") : QStringLiteral("video");
        option.frameRateX100 = 0;
        materialOptions.push_back(option);
    }
    lightingController_->setMaterialOptions(materialOptions);
}

void ServerWindow::rebuildLightingLibrary()
{
    if (lightingController_ == nullptr) {
        return;
    }
    protocol::LightingLibrary message;
    const QVector<lighting::LightingFileInfo> files = lightingController_->scanFiles();
    message.entries.reserve(static_cast<std::size_t>(files.size()));
    for (const lighting::LightingFileInfo& file : files) {
        protocol::LightingLibraryEntry entry;
        entry.fileName = file.fileName;
        const lighting::LightingEntry* association =
            lightingController_->associationForFile(QString::fromStdString(file.fileName));
        if (association != nullptr) {
            entry.name = association->name;
            entry.materialId = association->mediaMaterialId;
            entry.frameRateX100 = association->artrecFrameRateX100;
            entry.universes = association->universes;
            entry.durationUs = association->durationUs;
            entry.startPointUs = association->timecodeOffsetUs;
            entry.stopPointUs = association->stopPointUs;
        } else {
            entry.name = QFileInfo(QString::fromStdString(file.fileName))
                             .completeBaseName()
                             .toStdString();
            entry.frameRateX100 = file.artrec.frameRateX100;
            entry.universes = file.artrec.universes;
            entry.durationUs = file.artrec.durationUs;
            entry.startPointUs = 0;
            entry.stopPointUs = static_cast<std::int64_t>(file.artrec.durationUs);
        }
        // 起止点 = 素材侧起点(entry.timecodeOffsetUs) + 帧记录区首/末帧时间戳；
        // offset 缺失/为 0 时退回按帧记录的结果（与灯光库列表口径一致）。
        if (file.artrec.totalFrames > 0) {
            const std::int64_t mediaOffsetUs =
                association != nullptr ? association->timecodeOffsetUs : 0;
            entry.startPointUs = mediaOffsetUs + file.artrec.firstFrameTimestampUs;
            entry.stopPointUs = mediaOffsetUs + file.artrec.lastFrameTimestampUs;
        }
        message.entries.push_back(std::move(entry));
    }
    host_.setLightingLibrary(std::move(message));
}

} // namespace syncplayer::serverui
