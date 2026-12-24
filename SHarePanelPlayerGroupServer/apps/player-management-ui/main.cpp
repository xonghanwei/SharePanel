#include <QApplication>
#include <QButtonGroup>
#include <QComboBox>
#include <QCommandLineParser>
#include <QFile>
#include <QFileInfo>
#include <QFileDialog>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QStatusBar>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <cstdio>
#include <utility>
#include <memory>

#include "SharePanel/Runtime/SoftwareWatchdog.h"
#include "SharePanel/Supervisor/SupervisorControl.h"
#include "apps/player-management-ui/management_web_proxy.h"

namespace {

struct WallCell {
    QFrame* frame = nullptr;
    QLabel* image = nullptr;
    QLabel* caption = nullptr;
    QString guid;
};

class ManagementUi final : public QMainWindow {
public:
    ManagementUi(const QString& host, quint16 port, QWidget* parent = nullptr)
        : QMainWindow(parent), host_(host), port_(port)
    {
        setWindowTitle(QStringLiteral("播放器管理平台 · SharePanel Player Management"));
        resize(1440, 900);
        buildUi();
        connect(&net_, &QNetworkAccessManager::finished, this,
                [this](QNetworkReply* reply) { onReply(reply); });
        connect(refreshTimer_, &QTimer::timeout, this, [this]() { refresh(); });
        refreshTimer_->start(1000);
        refresh();
    }

    int requestCount() const { return requestCount_; }
    int roomCount() const { return totalRooms_; }
    int playerCount() const { return totalPlayers_; }

private:
    QUrl url(const QString& path, const QUrlQuery& query = {}) const
    {
        QUrl out(QStringLiteral("http://%1:%2%3").arg(host_).arg(port_).arg(path));
        if (query.isEmpty() == false) {
            out.setQuery(query);
        }
        return out;
    }

    void get(const QString& path, const QString& tag,
             const QUrlQuery& query = {})
    {
        QNetworkRequest request(url(path, query));
        request.setRawHeader("Accept", "application/json, image/jpeg");
        QNetworkReply* reply = net_.get(request);
        reply->setProperty("tag", tag);
        ++requestCount_;
    }

    void postJson(const QString& path, const QJsonObject& object,
                  const QString& tag)
    {
        QNetworkRequest request(url(path));
        request.setHeader(QNetworkRequest::ContentTypeHeader,
                          QStringLiteral("application/json"));
        QNetworkReply* reply = net_.post(
            request, QJsonDocument(object).toJson(QJsonDocument::Compact));
        reply->setProperty("tag", tag);
        ++requestCount_;
    }

    void buildUi()
    {
        auto* central = new QWidget(this);
        auto* root = new QVBoxLayout(central);
        root->setContentsMargins(6, 6, 6, 6);
        root->setSpacing(6);
        setCentralWidget(central);
        setStyleSheet(QStringLiteral(
            "QMainWindow,QWidget{background:#0d1117;color:#e6edf3}"
            "QPushButton{background:#212b3a;color:#dbe6f5;border:1px solid #334258;"
            "border-radius:4px;padding:4px 10px}"
            "QPushButton:hover{background:#2c405c}"
            "QLineEdit,QComboBox,QListWidget,QPlainTextEdit,QFrame{"
            "background:#0d1117;color:#e6edf3;border:1px solid #303b4d;border-radius:4px}"
            "QListWidget::item{padding:4px 6px;border-bottom:1px solid #1c2637}"
            "QListWidget::item:selected{background:#1f3a56;color:#fff}"));

        auto* header = new QHBoxLayout();
        auto* title = new QLabel(QStringLiteral("播放器管理平台"), this);
        title->setStyleSheet(QStringLiteral("font-size:16px;font-weight:600"));
        header->addWidget(title);
        summaryLabel_ = new QLabel(QStringLiteral("rooms=0/8 players=0"), this);
        header->addWidget(summaryLabel_);
        header->addStretch(1);
        roomCombo_ = new QComboBox(this);
        connect(roomCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
                this, [this](int) { selectedGuid_.clear(); refresh(); });
        header->addWidget(roomCombo_);
        auto* refreshButton = new QPushButton(QStringLiteral("刷新"), this);
        connect(refreshButton, &QPushButton::clicked, this, [this]() { refresh(); });
        header->addWidget(refreshButton);
        root->addLayout(header);

        auto* body = new QHBoxLayout();
        body->setSpacing(6);

        // Left: material library
        auto* left = new QVBoxLayout();
        auto* leftTitle = new QLabel(QStringLiteral("素材库"), this);
        leftTitle->setStyleSheet(QStringLiteral("font-weight:600;color:#9be0ff"));
        left->addWidget(leftTitle);
        auto* catRow = new QHBoxLayout();
        auto* catGroup = new QButtonGroup(this);
        catGroup->setExclusive(true);
        const QStringList cats{QStringLiteral("全部"), QStringLiteral("视频"),
                               QStringLiteral("音频"), QStringLiteral("灯光")};
        for (int i = 0; i < cats.size(); ++i) {
            auto* button = new QPushButton(cats.at(i), this);
            button->setCheckable(true);
            button->setChecked(i == 0);
            catGroup->addButton(button, i);
            catRow->addWidget(button);
        }
        connect(catGroup, QOverload<int>::of(&QButtonGroup::idClicked), this,
                [this](int id) {
                    category_ = id == 0 ? QString() : cats_.value(id - 1);
                    renderMaterials();
                });
        cats_ = cats.mid(1);
        left->addLayout(catRow);
        searchEdit_ = new QLineEdit(this);
        searchEdit_->setPlaceholderText(QStringLiteral("搜索素材..."));
        connect(searchEdit_, &QLineEdit::textChanged, this,
                [this](const QString&) { renderMaterials(); });
        left->addWidget(searchEdit_);
        materialList_ = new QListWidget(this);
        connect(materialList_, &QListWidget::itemClicked, this,
                [this](QListWidgetItem* item) {
                    selectedMaterial_ = item->data(Qt::UserRole).toString();
                    statusBar()->showMessage(
                        QStringLiteral("选中素材: %1").arg(selectedMaterial_));
                });
        left->addWidget(materialList_, 1);
        auto* materialActions = new QHBoxLayout();
        auto* addMaterial = new QPushButton(QStringLiteral("添加素材"), this);
        connect(addMaterial, &QPushButton::clicked, this, [this]() { uploadMaterial(); });
        auto* pushButton = new QPushButton(QStringLiteral("推送主播"), this);
        connect(pushButton, &QPushButton::clicked, this, [this]() { pushMaterial(); });
        materialActions->addWidget(addMaterial);
        materialActions->addWidget(pushButton);
        left->addLayout(materialActions);
        auto* leftPane = new QWidget(this);
        leftPane->setLayout(left);
        leftPane->setFixedWidth(250);
        body->addWidget(leftPane);

        // Center: 4x4 monitoring TV wall
        auto* center = new QVBoxLayout();
        auto* wallTitle = new QLabel(QStringLiteral("监控电视墙"), this);
        wallTitle->setStyleSheet(QStringLiteral("font-weight:600;color:#9be0ff"));
        center->addWidget(wallTitle);
        auto* toolbar = new QHBoxLayout();
        auto* playAll = new QPushButton(QStringLiteral("全部播放"), this);
        auto* stopAll = new QPushButton(QStringLiteral("全部停止"), this);
        auto* muteAll = new QPushButton(QStringLiteral("全部静音"), this);
        auto* unmuteAll = new QPushButton(QStringLiteral("取消静音"), this);
        auto* loadSelected = new QPushButton(QStringLiteral("加载选中素材"), this);
        connect(playAll, &QPushButton::clicked, this, [this]() {
            sendCard(QStringLiteral("av.cmd.play"), QStringLiteral("play"), 1);
        });
        connect(stopAll, &QPushButton::clicked, this, [this]() {
            sendCard(QStringLiteral("av.cmd.pause"), QStringLiteral("pause"), 0);
        });
        connect(muteAll, &QPushButton::clicked, this, [this]() {
            sendCard(QStringLiteral("av.cmd.mute"), QStringLiteral("mute"), 1);
        });
        connect(unmuteAll, &QPushButton::clicked, this, [this]() {
            sendCard(QStringLiteral("av.cmd.mute"), QStringLiteral("mute"), 0);
        });
        connect(loadSelected, &QPushButton::clicked, this, [this]() {
            const QString material = selectedMaterial_.isEmpty()
                ? QStringLiteral("demo.mp4") : selectedMaterial_;
            QJsonObject params;
            params.insert(QStringLiteral("materialId"), material);
            params.insert(QStringLiteral("value"), 1);
            sendCard(QStringLiteral("av.cmd.loadfile"), QStringLiteral("load_media"),
                     params);
        });
        wallInfo_ = new QLabel(this);
        toolbar->addWidget(playAll);
        toolbar->addWidget(stopAll);
        toolbar->addWidget(muteAll);
        toolbar->addWidget(unmuteAll);
        toolbar->addWidget(loadSelected);
        toolbar->addStretch(1);
        toolbar->addWidget(wallInfo_);
        center->addLayout(toolbar);
        auto* grid = new QGridLayout();
        grid->setSpacing(6);
        for (int row = 0; row < 4; ++row) {
            for (int col = 0; col < 4; ++col) {
                WallCell cell;
                cell.frame = new QFrame(this);
                cell.frame->setFrameShape(QFrame::StyledPanel);
                cell.frame->setMinimumSize(160, 110);
                auto* layout = new QVBoxLayout(cell.frame);
                layout->setContentsMargins(0, 0, 0, 0);
                layout->setSpacing(0);
                cell.image = new QLabel(QStringLiteral("无信号"), cell.frame);
                cell.image->setAlignment(Qt::AlignCenter);
                cell.image->setStyleSheet(QStringLiteral(
                    "background:#05070b;color:#7f8ea6;font-size:15px;font-weight:600"));
                cell.caption = new QLabel(cell.frame);
                cell.caption->setStyleSheet(QStringLiteral(
                    "background:#0d1117;color:#dbe6f5;padding:2px 4px;font-size:11px"));
                cell.caption->setWordWrap(false);
                layout->addWidget(cell.image, 1);
                layout->addWidget(cell.caption);
                cell.frame->setProperty("cellIndex", row * 4 + col);
                cell.frame->installEventFilter(this);
                grid->addWidget(cell.frame, row, col);
                cells_.push_back(cell);
            }
        }
        center->addLayout(grid, 1);
        body->addLayout(center, 1);

        // Right: player connections
        auto* right = new QVBoxLayout();
        auto* rightTitle = new QLabel(QStringLiteral("播放器连接"), this);
        rightTitle->setStyleSheet(QStringLiteral("font-weight:600;color:#9be0ff"));
        right->addWidget(rightTitle);
        playerCountLabel_ = new QLabel(QStringLiteral("0 在线"), this);
        right->addWidget(playerCountLabel_);
        playerList_ = new QListWidget(this);
        connect(playerList_, &QListWidget::itemClicked, this,
                [this](QListWidgetItem* item) {
                    selectedGuid_ = item->data(Qt::UserRole).toString();
                    renderWall();
                });
        right->addWidget(playerList_, 1);
        auto* volume = new QPushButton(QStringLiteral("音量 66"), this);
        connect(volume, &QPushButton::clicked, this, [this]() {
            QJsonObject params;
            params.insert(QStringLiteral("value"), 66);
            sendCard(QStringLiteral("av.cmd.volume"), QStringLiteral("volume"),
                     params);
        });
        right->addWidget(volume);
        auto* playSel = new QPushButton(QStringLiteral("选中播放"), this);
        auto* stopSel = new QPushButton(QStringLiteral("选中停止"), this);
        connect(playSel, &QPushButton::clicked, this, [this]() {
            QJsonObject params;
            params.insert(QStringLiteral("value"), 1);
            sendCard(QStringLiteral("av.cmd.play"), QStringLiteral("play"), params);
        });
        connect(stopSel, &QPushButton::clicked, this, [this]() {
            QJsonObject params;
            params.insert(QStringLiteral("value"), 0);
            sendCard(QStringLiteral("av.cmd.pause"), QStringLiteral("pause"), params);
        });
        auto* selRow = new QHBoxLayout();
        selRow->addWidget(playSel);
        selRow->addWidget(stopSel);
        right->addLayout(selRow);
        auto* rightPane = new QWidget(this);
        rightPane->setLayout(right);
        rightPane->setFixedWidth(250);
        body->addWidget(rightPane);
        root->addLayout(body, 1);

        // 日志统一由日志服务器 19630 集中查询与按日期筛选，本界面不再显示日志
        auto* logHint = new QLabel(
            QStringLiteral("全部日志统一由日志服务器 19630 集中管理与按日期查询"), this);
        logHint->setStyleSheet(QStringLiteral("color:#7a8894;font-size:12px;"));
        root->addWidget(logHint);
        statusBar()->showMessage(QStringLiteral("连接 %1:%2").arg(host_).arg(port_));
    }

    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() == QEvent::MouseButtonPress) {
            for (int i = 0; i < cells_.size(); ++i) {
                if (cells_.at(i).frame == watched && !cells_.at(i).guid.isEmpty()) {
                    selectedGuid_ = cells_.at(i).guid;
                    renderWall();
                    return true;
                }
            }
        }
        return QMainWindow::eventFilter(watched, event);
    }

    void refresh()
    {
        get(QStringLiteral("/api/rooms"), QStringLiteral("rooms"));
        get(QStringLiteral("/api/players"), QStringLiteral("players"));
        if (groupId_ != 0) {
            QUrlQuery query;
            query.addQueryItem(QStringLiteral("groupId"), QString::number(groupId_));
            get(QStringLiteral("/api/files"), QStringLiteral("files"), query);
        }
    }

    void onReply(QNetworkReply* reply)
    {
        reply->deleteLater();
        const QByteArray body = reply->readAll();
        const QString tag = reply->property("tag").toString();
        if (reply->error() != QNetworkReply::NoError) {
            statusBar()->showMessage(
                QStringLiteral("请求 %1 失败: %2").arg(tag, reply->errorString()));
            return;
        }
        if (tag == QStringLiteral("frame")) {
            const QString guid = reply->property("guid").toString();
            for (auto& cell : cells_) {
                if (cell.guid == guid) {
                    QPixmap pixmap;
                    if (pixmap.loadFromData(body, "JPEG")) {
                        cell.image->setPixmap(pixmap.scaled(
                            cell.image->size(), Qt::KeepAspectRatio,
                            Qt::SmoothTransformation));
                        cell.image->setStyleSheet(QStringLiteral("background:#05070b"));
                    }
                }
            }
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(body);
        if (!doc.isArray() && !doc.isObject()) {
            return;
        }
        if (tag == QStringLiteral("rooms")) {
            const QJsonArray array = doc.array();
            roomViews_ = array;
            totalRooms_ = array.size();
            const int prev = groupId_;
            roomCombo_->blockSignals(true);
            roomCombo_->clear();
            for (const auto& value : array) {
                const QJsonObject room = value.toObject();
                roomCombo_->addItem(
                    QStringLiteral("房间 %1 / 分组 %2")
                        .arg(room.value(QStringLiteral("roomId")).toInt())
                        .arg(room.value(QStringLiteral("groupId")).toInt()),
                    room.value(QStringLiteral("groupId")).toInt());
            }
            roomCombo_->blockSignals(false);
            if (prev != 0) {
                const int index = roomCombo_->findData(prev);
                if (index >= 0) roomCombo_->setCurrentIndex(index);
            }
            if (array.size() > 0) {
                groupId_ = roomCombo_->currentData().toInt();
                const QJsonObject first = array.at(0).toObject();
                maxRooms_ = first.value(QStringLiteral("maxRooms")).toInt(8);
                roomInfo_ = first;
            }
            summaryLabel_->setText(QStringLiteral("rooms=%1/%2 players=%3")
                                       .arg(totalRooms_).arg(maxRooms_).arg(totalPlayers_));
        } else if (tag == QStringLiteral("players")) {
            playerViews_ = doc.array();
            int total = 0;
            for (const auto& value : playerViews_) {
                total += value.toObject().value(QStringLiteral("members")).toArray().size();
            }
            totalPlayers_ = total;
            summaryLabel_->setText(QStringLiteral("rooms=%1/%2 players=%3")
                                       .arg(totalRooms_).arg(maxRooms_).arg(totalPlayers_));
            renderWall();
            renderPlayerList();
        } else if (tag == QStringLiteral("files")) {
            files_ = doc.array();
            renderMaterials();
        } else if (tag == QStringLiteral("logs")) {
        } else if (tag == QStringLiteral("command") || tag == QStringLiteral("upload") ||
                   tag == QStringLiteral("push")) {
            const QJsonObject result = doc.object();
            statusBar()->showMessage(
                QStringLiteral("%1: %2").arg(tag,
                    result.value(QStringLiteral("ok")).toBool()
                        ? QStringLiteral("OK") : result.value(QStringLiteral("error")).toString()));
            refresh();
        }
    }

    QJsonObject currentRoom() const
    {
        for (const auto& value : std::as_const(roomViews_)) {
            const QJsonObject room = value.toObject();
            if (room.value(QStringLiteral("groupId")).toInt() == groupId_) {
                return room;
            }
        }
        return {};
    }

    QJsonObject currentPlayerView() const
    {
        for (const auto& value : std::as_const(playerViews_)) {
            const QJsonObject view = value.toObject();
            if (view.value(QStringLiteral("groupId")).toInt() == groupId_) {
                return view;
            }
        }
        return {};
    }

    void renderMaterials()
    {
        materialList_->clear();
        const QString key = searchEdit_->text().trimmed().toLower();
        for (const auto& value : files_) {
            const QJsonObject file = value.toObject();
            const QString path = file.value(QStringLiteral("path")).toString();
            const QString category = file.value(QStringLiteral("category")).toString();
            if (!category_.isEmpty() && category != category_) continue;
            if (!key.isEmpty() && !path.toLower().contains(key)) continue;
            auto* item = new QListWidgetItem(
                QStringLiteral("%1  [%2 %3KB]")
                    .arg(path, category)
                    .arg((file.value(QStringLiteral("size")).toDouble() + 1023) / 1024),
                materialList_);
            item->setData(Qt::UserRole, path);
            if (path == selectedMaterial_) materialList_->setCurrentItem(item);
        }
    }

    void renderWall()
    {
        const QJsonObject view = currentPlayerView();
        QList<QJsonObject> members;
        for (const auto& value : view.value(QStringLiteral("members")).toArray()) {
            members.append(value.toObject());
        }
        std::sort(members.begin(), members.end(),
                  [](const QJsonObject& a, const QJsonObject& b) {
                      return b.value(QStringLiteral("primary")).toBool() -
                             a.value(QStringLiteral("primary")).toBool();
                  });
        for (int i = 0; i < cells_.size(); ++i) {
            auto& cell = cells_[i];
            if (i >= members.size()) {
                cell.guid.clear();
                cell.image->setText(QStringLiteral("无信号"));
                cell.image->setPixmap({});
                cell.image->setStyleSheet(QStringLiteral(
                    "background:#05070b;color:#7f8ea6;font-size:15px;font-weight:600"));
                cell.caption->clear();
                cell.frame->setStyleSheet(QStringLiteral(""));
                continue;
            }
            const QJsonObject member = members.at(i);
            cell.guid = member.value(QStringLiteral("guid")).toString();
            const QString role = member.value(QStringLiteral("primary")).toBool()
                ? QStringLiteral("[主播]") : QStringLiteral("[分播]");
            const QString state = member.value(QStringLiteral("playing")).toBool()
                ? QStringLiteral("[播放]") : QStringLiteral("[待机]");
            cell.caption->setText(role + state +
                (member.value(QStringLiteral("waitingNewPrimary")).toBool()
                     ? QStringLiteral("[等待新主播]") : QString()) +
                member.value(QStringLiteral("name")).toString());
            cell.frame->setStyleSheet(
                member.value(QStringLiteral("primary")).toBool()
                    ? QStringLiteral("QFrame{border:1px solid #2d8fd0}")
                    : QStringLiteral("QFrame{border:1px solid #28354d}"));
            if (member.value(QStringLiteral("hasFrame")).toBool()) {
                QUrlQuery query;
                query.addQueryItem(QStringLiteral("groupId"), QString::number(groupId_));
                query.addQueryItem(QStringLiteral("guid"), cell.guid);
                query.addQueryItem(QStringLiteral("t"), QString::number(frameTick_));
                QNetworkRequest request(url(QStringLiteral("/api/frame"), query));
                QNetworkReply* reply = net_.get(request);
                reply->setProperty("tag", QStringLiteral("frame"));
                reply->setProperty("guid", cell.guid);
            } else {
                cell.image->setText(QStringLiteral("无信号"));
                cell.image->setPixmap({});
                cell.image->setStyleSheet(QStringLiteral(
                    "background:#05070b;color:#7f8ea6;font-size:15px;font-weight:600"));
            }
        }
        ++frameTick_;
        const QJsonObject room = currentRoom();
        wallInfo_->setText(
            QStringLiteral("device=%1 replicas=%2/%3 waiting=%4")
                .arg(room.value(QStringLiteral("deviceAddress")).toString())
                .arg(room.value(QStringLiteral("replicaCount")).toInt())
                .arg(room.value(QStringLiteral("maxReplicasPerRoom")).toInt())
                .arg(view.value(QStringLiteral("waitingNewPrimary")).toBool()
                         ? QStringLiteral("YES") : QStringLiteral("NO")));
    }

    void renderPlayerList()
    {
        const QJsonObject view = currentPlayerView();
        const QJsonArray members = view.value(QStringLiteral("members")).toArray();
        playerCountLabel_->setText(QStringLiteral("%1 在线").arg(members.size()));
        playerList_->clear();
        for (const auto& value : members) {
            const QJsonObject member = value.toObject();
            const QString guid = member.value(QStringLiteral("guid")).toString();
            const QString role = member.value(QStringLiteral("primary")).toBool()
                ? QStringLiteral("[主播]") : QStringLiteral("[分播]");
            const QString state = member.value(QStringLiteral("playing")).toBool()
                ? QStringLiteral("[播放]") : QStringLiteral("[待机]");
            auto* item = new QListWidgetItem(
                role + state + member.value(QStringLiteral("name")).toString() +
                    QStringLiteral("  (%1)").arg(member.value(QStringLiteral("connState")).toString()),
                playerList_);
            item->setData(Qt::UserRole, guid);
            if (guid == selectedGuid_) playerList_->setCurrentItem(item);
        }
    }

    void sendCard(const QString& cardId, const QString& action,
                  const QJsonValue& value)
    {
        if (groupId_ == 0) {
            statusBar()->showMessage(QStringLiteral("未选择房间"));
            return;
        }
        QJsonObject params;
        params.insert(QStringLiteral("value"), value);
        if (action == QStringLiteral("load_media")) {
            params.insert(QStringLiteral("materialId"),
                          selectedMaterial_.isEmpty() ? QStringLiteral("demo.mp4")
                                                      : selectedMaterial_);
        }
        QJsonObject request;
        request.insert(QStringLiteral("groupId"), groupId_);
        request.insert(QStringLiteral("cardId"), cardId);
        request.insert(QStringLiteral("action"), action);
        request.insert(QStringLiteral("params"), params);
        postJson(QStringLiteral("/api/command"), request, QStringLiteral("command"));
    }

    void uploadMaterial()
    {
        if (groupId_ == 0) return;
        const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("添加素材"));
        if (path.isEmpty()) return;
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) return;
        QUrlQuery query;
        query.addQueryItem(QStringLiteral("groupId"), QString::number(groupId_));
        query.addQueryItem(QStringLiteral("category"),
                           category_.isEmpty() ? QStringLiteral("视频") : category_);
        query.addQueryItem(QStringLiteral("path"), QFileInfo(path).fileName());
        QNetworkRequest request(url(QStringLiteral("/api/upload"), query));
        request.setHeader(QNetworkRequest::ContentTypeHeader,
                          QStringLiteral("application/octet-stream"));
        QNetworkReply* reply = net_.post(request, file.readAll());
        reply->setProperty("tag", QStringLiteral("upload"));
    }

    void pushMaterial()
    {
        if (groupId_ == 0 || selectedMaterial_.isEmpty()) {
            statusBar()->showMessage(QStringLiteral("请先选中素材"));
            return;
        }
        QJsonObject view = currentPlayerView();
        QString primaryGuid;
        for (const auto& value : view.value(QStringLiteral("members")).toArray()) {
            if (value.toObject().value(QStringLiteral("primary")).toBool()) {
                primaryGuid = value.toObject().value(QStringLiteral("guid")).toString();
                break;
            }
        }
        QJsonObject request;
        request.insert(QStringLiteral("kind"), QStringLiteral("file.command"));
        request.insert(QStringLiteral("groupId"), groupId_);
        request.insert(QStringLiteral("op"), QStringLiteral("push"));
        request.insert(QStringLiteral("category"),
                       category_.isEmpty() ? QStringLiteral("视频") : category_);
        request.insert(QStringLiteral("path"), selectedMaterial_);
        request.insert(QStringLiteral("targetGuid"), primaryGuid);
        postJson(QStringLiteral("/api/file-command"), request, QStringLiteral("push"));
    }

    QString host_;
    quint16 port_ = 19610;
    QNetworkAccessManager net_;
    QTimer* refreshTimer_ = new QTimer(this);
    QLabel* summaryLabel_ = nullptr;
    QLabel* wallInfo_ = nullptr;
    QLabel* playerCountLabel_ = nullptr;
    QComboBox* roomCombo_ = nullptr;
    QLineEdit* searchEdit_ = nullptr;
    QListWidget* materialList_ = nullptr;
    QListWidget* playerList_ = nullptr;
    QVector<WallCell> cells_;
    QStringList cats_;
    QString category_;
    QString selectedMaterial_;
    QString selectedGuid_;
    QJsonArray roomViews_;
    QJsonArray playerViews_;
    QJsonArray files_;
    QJsonObject roomInfo_;
    int groupId_ = 0;
    int maxRooms_ = 8;
    int totalPlayers_ = 0;
    int totalRooms_ = 0;
    int requestCount_ = 0;
    int frameTick_ = 0;
};

} // namespace

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("SharePanel"));
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("SharePanel Player Management UI"));
    parser.addHelpOption();
    sc::addSoftwareWatchdogOptions(parser);
    parser.addOptions({
        {QStringLiteral("host"), QStringLiteral("Monitor Web host"),
         QStringLiteral("host"), QStringLiteral("127.0.0.1")},
        {QStringLiteral("port"), QStringLiteral("Monitor Web HTTP port"),
         QStringLiteral("port"), QStringLiteral("19610")},
        {QStringLiteral("web-port"),
         QStringLiteral("Local embedded Web console port (0 disables)"),
         QStringLiteral("port"), QStringLiteral("19710")},
        {QStringLiteral("web-ws-port"),
         QStringLiteral("Local embedded Web console WebSocket port (default web-port+1)"),
         QStringLiteral("port"), QStringLiteral("0")},
        {QStringLiteral("self-test-ms"),
         QStringLiteral("Run headless for N ms then print UI_READY and exit 0"),
         QStringLiteral("ms")},
    });
    parser.process(app);
    const QString host = parser.value(QStringLiteral("host"));
    bool portOk = false;
    const quint16 port = static_cast<quint16>(parser.value(QStringLiteral("port")).toUInt(&portOk));
    if (!portOk || port == 0) {
        std::fprintf(stderr, "[player-ui] invalid --port\n");
        return 2;
    }
    bool webPortOk = false;
    const quint16 webPort = static_cast<quint16>(
        parser.value(QStringLiteral("web-port")).toUInt(&webPortOk));
    if (!webPortOk) {
        std::fprintf(stderr, "[player-ui] invalid --web-port\n");
        return 2;
    }
    bool webWsPortOk = false;
    const quint16 webWsPort = static_cast<quint16>(
        parser.value(QStringLiteral("web-ws-port")).toUInt(&webWsPortOk));
    if (!webWsPortOk) {
        std::fprintf(stderr, "[player-ui] invalid --web-ws-port\n");
        return 2;
    }

    ManagementUi ui(host, port);
    sc::supervisor::SupervisorControl::attach(
        app, {}, [&ui](bool visible) {
            ui.setVisible(visible);
            std::printf("[player-ui] SUPERVISOR_UI_VISIBILITY visible=%d\n",
                        visible ? 1 : 0);
            std::fflush(stdout);
        });
    std::unique_ptr<spgs::ui::ManagementWebProxy> webProxy;
    if (webPort > 0) {
        webProxy = std::make_unique<spgs::ui::ManagementWebProxy>(
            host, port, webPort, webWsPort);
        QString webError;
        if (!webProxy->start(&webError)) {
            std::fprintf(stderr, "[player-ui] embedded web start failed: %s\n",
                         webError.toUtf8().constData());
            return 3;
        }
    }
    const int selfTestMs = parser.value(QStringLiteral("self-test-ms")).toInt();
    if (selfTestMs > 0) {
        QTimer::singleShot(selfTestMs, &app, [&]() {
            std::printf("UI_READY host=%s port=%u requests=%d rooms=%d players=%d "
                        "web-port=%u web-ws-port=%u web-requests=%d\n",
                        host.toUtf8().constData(), static_cast<unsigned>(port),
                        ui.requestCount(), ui.roomCount(), ui.playerCount(),
                        static_cast<unsigned>(webProxy ? webProxy->port() : 0),
                        static_cast<unsigned>(webProxy ? webProxy->wsPort() : 0),
                        webProxy ? webProxy->requestCount() : 0);
            std::fflush(stdout);
            app.exit(0);
        });
    }
    if (!parser.isSet(QStringLiteral("self-test-ms"))) {
        ui.show();
    }
    auto watchdog = sc::startSoftwareWatchdog(
        parser, QStringLiteral("音视频管理服务器桌面界面"), &app);
    return app.exec();
}
