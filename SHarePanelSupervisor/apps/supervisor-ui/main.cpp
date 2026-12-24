#include <algorithm>

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCommandLineParser>
#include <QDateTime>
#include <QDesktopServices>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMainWindow>
#include <QMenu>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPainter>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStatusBar>
#include <QSystemTrayIcon>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QUrl>

#include "SharePanel/Runtime/SoftwareWatchdog.h"
#include <QVBoxLayout>
#include <QWidget>

#include <iostream>

namespace {

QString stateText(const QString& state) {
    if (state == QLatin1String("running")) return QStringLiteral("运行中");
    if (state == QLatin1String("stopped")) return QStringLiteral("已停止");
    if (state == QLatin1String("starting")) return QStringLiteral("启动中");
    if (state == QLatin1String("stopping")) return QStringLiteral("停止中");
    if (state == QLatin1String("restarting")) return QStringLiteral("重启中");
    if (state == QLatin1String("restart_pending")) return QStringLiteral("等待重启");
    if (state == QLatin1String("unhealthy")) return QStringLiteral("异常");
    if (state == QLatin1String("quarantined")) return QStringLiteral("已隔离");
    return state.isEmpty() ? QStringLiteral("未知") : state;
}

QString healthText(const QString& health) {
    if (health == QLatin1String("healthy")) return QStringLiteral("健康");
    if (health == QLatin1String("unhealthy")) return QStringLiteral("异常");
    if (health == QLatin1String("unknown")) return QStringLiteral("无探针");
    return health.isEmpty() ? QStringLiteral("未知") : health;
}

QString onlineText(const QJsonObject& process) {
    if (process.value(QStringLiteral("state")).toString() != QLatin1String("running")) {
        return QStringLiteral("离线");
    }
    return process.value(QStringLiteral("health")).toString() == QLatin1String("unhealthy")
               ? QStringLiteral("异常")
               : QStringLiteral("在线");
}

QString startedText(qint64 startedAtMs) {
    if (startedAtMs <= 0) return QStringLiteral("-");
    const QDateTime started = QDateTime::fromMSecsSinceEpoch(startedAtMs);
    const qint64 seconds = std::max<qint64>(0, (QDateTime::currentMSecsSinceEpoch() - startedAtMs) / 1000);
    const qint64 days = seconds / 86400;
    const qint64 hours = (seconds % 86400) / 3600;
    const qint64 minutes = (seconds % 3600) / 60;
    return started.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")) +
           QStringLiteral("\n已运行 %1天 %2小时 %3分 %4秒")
               .arg(days).arg(hours).arg(minutes).arg(seconds % 60);
}

bool isActiveState(const QString& state) {
    return state == QLatin1String("running") || state == QLatin1String("starting") ||
           state == QLatin1String("stopping") || state == QLatin1String("restarting") ||
           state == QLatin1String("restart_pending");
}

class SupervisorClient final : public QObject {
    Q_OBJECT
public:
    SupervisorClient(QString host, quint16 port, QObject* parent = nullptr)
        : QObject(parent),
          baseUrl_(QStringLiteral("http://%1:%2").arg(host).arg(port)) {
        connect(&manager_, &QNetworkAccessManager::finished, this,
                [this](QNetworkReply* reply) {
                    reply->deleteLater();
                    const QByteArray body = reply->readAll();
                    const int status = reply->attribute(
                        QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    QJsonParseError parseError;
                    const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
                    const QJsonObject object =
                        (parseError.error == QJsonParseError::NoError && doc.isObject())
                            ? doc.object() : QJsonObject();
                    const QString error = object.value(QStringLiteral("error")).toString();
                    if (reply->error() != QNetworkReply::NoError || status != 200 ||
                        !object.value(QStringLiteral("ok")).toBool()) {
                        emit failed(error.isEmpty() ? reply->errorString() : error);
                        return;
                    }
                    const QString path = reply->url().path();
                    if (path == QLatin1String("/api/state")) {
                        emit stateReady(object);
                    } else if (path == QLatin1String("/api/logs")) {
                        emit logsReady(object.value(QStringLiteral("logs")).toArray(),
                                       object.value(QStringLiteral("process")).toString());
                    } else {
                        emit commandDone(object.value(QStringLiteral("command")).toString(),
                                         object.value(QStringLiteral("name")).toString());
                    }
                });
    }

    void getState() { get(QStringLiteral("/api/state")); }

    void getLogs(const QString& name, int limit) {
        get(QStringLiteral("/api/logs?name=%1&limit=%2")
                .arg(QString::fromUtf8(QUrl::toPercentEncoding(name)))
                .arg(limit));
    }

    void postAction(const QString& action, const QString& name) {
        QJsonObject body{{QStringLiteral("name"), name}};
        post(QStringLiteral("/api/process/") + action, body);
    }

    void postUiVisibility(bool visible, const QString& name = QString()) {
        QJsonObject body{{QStringLiteral("visible"), visible}};
        if (!name.isEmpty()) {
            body.insert(QStringLiteral("name"), name);
        }
        post(QStringLiteral("/api/ui/visibility"), body);
    }

    void postReload() { post(QStringLiteral("/api/reload"), QJsonObject()); }

signals:
    void stateReady(const QJsonObject& state);
    void logsReady(const QJsonArray& logs, const QString& process);
    void commandDone(const QString& command, const QString& name);
    void failed(const QString& error);

private:
    void get(const QString& path) {
        QNetworkRequest request(QUrl(baseUrl_ + path));
        request.setHeader(QNetworkRequest::UserAgentHeader,
                          QStringLiteral("SharePanelSupervisorUI/2.0"));
        manager_.get(request);
    }

    void post(const QString& path, const QJsonObject& body) {
        QNetworkRequest request(QUrl(baseUrl_ + path));
        request.setHeader(QNetworkRequest::ContentTypeHeader,
                          QStringLiteral("application/json"));
        manager_.post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
    }

    QString baseUrl_;
    QNetworkAccessManager manager_;
};

QPixmap makeTrayIcon(const QString& level) {
    QPixmap pixmap(32, 32);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setBrush(QColor(0x16, 0x1d, 0x25));
    painter.setPen(QPen(QColor(0x3b, 0x82, 0xf6), 2));
    painter.drawRoundedRect(2, 2, 28, 28, 7, 7);
    const QColor dot = level == QLatin1String("healthy") ? QColor(0x4a, 0xde, 0x80)
                       : level == QLatin1String("warn")  ? QColor(0xfb, 0xbf, 0x24)
                                                        : QColor(0xf8, 0x71, 0x71);
    painter.setBrush(dot);
    painter.setPen(Qt::NoPen);
    painter.drawEllipse(QPoint(23, 9), 4, 4);
    painter.setPen(QColor(0xe5, 0xed, 0xf5));
    QFont font = painter.font();
    font.setBold(true);
    font.setPointSize(12);
    painter.setFont(font);
    painter.drawText(QRect(4, 5, 22, 22), Qt::AlignCenter, QStringLiteral("S"));
    painter.end();
    return pixmap;
}

class SupervisorUiWindow final : public QMainWindow {
public:
    SupervisorUiWindow(SupervisorClient* client, const QString& host, quint16 port,
                       int intervalMs, bool startMinimized, int selfTestMs,
                       QWidget* parent = nullptr)
        : QMainWindow(parent),
          client_(client),
          webUrl_(QStringLiteral("http://%1:%2/").arg(host).arg(port)),
          selfTestMs_(selfTestMs) {
        setWindowTitle(QStringLiteral("SharePanel 守护进程 · 任务托盘控制台"));
        resize(1180, 720);

        auto* central = new QWidget(this);
        auto* root = new QVBoxLayout(central);
        root->setContentsMargins(14, 14, 14, 14);
        root->setSpacing(10);
        setCentralWidget(central);

        auto* top = new QHBoxLayout();
        statusLabel_ = new QLabel(QStringLiteral("正在连接 %1...").arg(webUrl_), this);
        top->addWidget(statusLabel_, 1);
        auto* refreshBtn = new QPushButton(QStringLiteral("刷新"), this);
        auto* openWebBtn = new QPushButton(QStringLiteral("打开 Web 控制台"), this);
        auto* reloadBtn = new QPushButton(QStringLiteral("重载配置"), this);
        auto* showAllUiBtn = new QPushButton(QStringLiteral("显示所有 UI"), this);
        auto* hideAllUiBtn = new QPushButton(QStringLiteral("隐藏所有 UI"), this);
        auto* autoRefresh = new QCheckBox(QStringLiteral("自动刷新"), this);
        autoRefresh->setChecked(true);
        connect(showAllUiBtn, &QPushButton::clicked, this,
                [this]() { client_->postUiVisibility(true); });
        connect(hideAllUiBtn, &QPushButton::clicked, this,
                [this]() { client_->postUiVisibility(false); });
        top->addWidget(autoRefresh);
        top->addWidget(showAllUiBtn);
        top->addWidget(hideAllUiBtn);
        top->addWidget(refreshBtn);
        top->addWidget(openWebBtn);
        top->addWidget(reloadBtn);
        root->addLayout(top);

        table_ = new QTableWidget(0, 13, this);
        table_->setHorizontalHeaderLabels({
            QStringLiteral("中文名称"), QStringLiteral("进程名"), QStringLiteral("Web 地址"),
            QStringLiteral("在线状态"), QStringLiteral("状态"), QStringLiteral("健康"),
            QStringLiteral("PID"), QStringLiteral("启动时间 / 运行时长"),
            QStringLiteral("重启"), QStringLiteral("退出码"),
            QStringLiteral("探针 / 自启动"), QStringLiteral("命令"), QStringLiteral("操作")});
        table_->setSelectionBehavior(QAbstractItemView::SelectRows);
        table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table_->verticalHeader()->setVisible(false);
        table_->horizontalHeader()->setStretchLastSection(false);
        table_->setColumnWidth(0, 190);
        table_->setColumnWidth(1, 190);
        table_->setColumnWidth(2, 240);
        table_->setColumnWidth(3, 75);
        table_->setColumnWidth(4, 90);
        table_->setColumnWidth(5, 80);
        table_->setColumnWidth(6, 75);
        table_->setColumnWidth(7, 200);
        table_->setColumnWidth(8, 60);
        table_->setColumnWidth(9, 75);
        table_->setColumnWidth(10, 175);
        table_->setColumnWidth(11, 320);
        table_->setColumnWidth(12, 450);
        root->addWidget(table_, 1);

        auto* logBar = new QHBoxLayout();
        logBar->addWidget(new QLabel(QStringLiteral("运行日志"), this));
        logProcess_ = new QComboBox(this);
        logLimit_ = new QComboBox(this);
        logLimit_->addItem(QStringLiteral("60 行"), 60);
        logLimit_->addItem(QStringLiteral("150 行"), 150);
        logLimit_->addItem(QStringLiteral("300 行"), 300);
        logLimit_->setCurrentIndex(1);
        auto* logRefreshBtn = new QPushButton(QStringLiteral("刷新日志"), this);
        logBar->addWidget(logProcess_, 1);
        logBar->addWidget(logLimit_);
        logBar->addWidget(logRefreshBtn);
        root->addLayout(logBar);

        logView_ = new QPlainTextEdit(this);
        logView_->setReadOnly(true);
        logView_->setMaximumBlockCount(1000);
        logView_->setStyleSheet(QStringLiteral(
            "QPlainTextEdit{background:#0b1016;color:#dde3e8;"
            "font:12px 'Consolas','Courier New',monospace;}"));
        root->addWidget(logView_, 1);

        trayIcon_ = new QSystemTrayIcon(makeTrayIcon(QStringLiteral("error")), this);
        trayIcon_->setToolTip(QStringLiteral("SharePanel 守护进程 · 连接中"));
        auto* trayMenu = new QMenu(this);
        trayMenu->addAction(QStringLiteral("打开控制台"), this, [this]() {
            show();
            raise();
            activateWindow();
        });
        trayMenu->addAction(QStringLiteral("刷新状态"), this, [this]() { refresh(); });
        trayMenu->addSeparator();
        traySummaryAction_ = trayMenu->addAction(QStringLiteral("等待状态..."));
        traySummaryAction_->setEnabled(false);
        trayMenu->addSeparator();
        trayMenu->addAction(QStringLiteral("退出托盘界面（不影响守护进程）"), this,
                            [this]() { close(); });
        trayIcon_->setContextMenu(trayMenu);
        connect(trayIcon_, &QSystemTrayIcon::activated, this,
                [this](QSystemTrayIcon::ActivationReason reason) {
                    if (reason == QSystemTrayIcon::DoubleClick ||
                        reason == QSystemTrayIcon::Trigger) {
                        if (isVisible() && QSystemTrayIcon::isSystemTrayAvailable()) {
                            hide();
                        } else {
                            show();
                            raise();
                            activateWindow();
                        }
                    }
                });
        trayIcon_->show();
        if (!QSystemTrayIcon::isSystemTrayAvailable()) {
            statusBar()->showMessage(
                QStringLiteral("当前环境没有系统托盘，使用主窗口管理；Web 控制台仍可用"), 8000);
        }

        connect(refreshBtn, &QPushButton::clicked, this,
                [this]() { refresh(); });
        connect(openWebBtn, &QPushButton::clicked, this, [this]() {
            QDesktopServices::openUrl(QUrl(webUrl_));
        });
        connect(reloadBtn, &QPushButton::clicked, this, [this]() {
            client_->postReload();
        });
        connect(logRefreshBtn, &QPushButton::clicked, this, [this]() { refreshLogs(); });
        connect(logProcess_, QOverload<int>::of(&QComboBox::currentIndexChanged),
                this, [this](int) { refreshLogs(); });
        connect(logLimit_, QOverload<int>::of(&QComboBox::currentIndexChanged),
                this, [this](int) { refreshLogs(); });
        connect(table_, &QTableWidget::cellClicked, this,
                [this](int row, int) {
                    auto* item = table_->item(row, 0);
                    if (!item) return;
                    const QString name = item->data(Qt::UserRole).toString();
                    selectedName_ = name;
                    const int index = logProcess_->findData(name);
                    if (index >= 0) {
                        logProcess_->setCurrentIndex(index);
                    }
                });
        connect(autoRefresh, &QCheckBox::toggled, this, [this, intervalMs](bool enabled) {
            timer_.stop();
            if (enabled) {
                timer_.start(intervalMs);
            }
        });
        connect(client_, &SupervisorClient::stateReady, this,
                [this](const QJsonObject& state) { onState(state); });
        connect(client_, &SupervisorClient::logsReady, this,
                [this](const QJsonArray& logs, const QString& name) {
                    onLogs(logs, name);
                });
        connect(client_, &SupervisorClient::commandDone, this,
                [this](const QString& command, const QString& name) {
                    statusBar()->showMessage(
                        QStringLiteral("%1 %2 已执行").arg(name, command), 4000);
                    refresh();
                });
        connect(client_, &SupervisorClient::failed, this, [this](const QString& error) {
            statusLabel_->setText(QStringLiteral("连接失败：%1").arg(error));
            trayIcon_->setIcon(makeTrayIcon(QStringLiteral("error")));
            trayIcon_->setToolTip(QStringLiteral("SharePanel 守护进程 · 连接失败"));
            statusBar()->showMessage(error, 6000);
        });

        timer_.setInterval(intervalMs);
        timer_.start();
        refresh();
        // Without a system tray host, hiding the window would strand the user.
        if (startMinimized && QSystemTrayIcon::isSystemTrayAvailable()) {
            hide();
        } else {
            show();
        }
        if (selfTestMs_ > 0) {
            QTimer::singleShot(selfTestMs_, this, [this]() {
                if (lastState_.isEmpty()) {
                    std::cerr << "UI_READY failed: no state from " << webUrl_.toStdString() << "\n";
                    QApplication::quit();
                    return;
                }
                std::cout << "UI_READY host=" << webUrl_.toStdString()
                          << " processes=" << lastState_.value(QStringLiteral("processCount")).toInt()
                          << " running=" << lastState_.value(QStringLiteral("runningCount")).toInt()
                          << " tray=" << (QSystemTrayIcon::isSystemTrayAvailable() ? "yes" : "no")
                          << std::endl;
                QApplication::quit();
            });
        }
    }

private:
    void refresh() { client_->getState(); }

    void refreshLogs() {
        const QString name = logProcess_->currentData().toString();
        if (name.isEmpty()) {
            return;
        }
        client_->getLogs(name, logLimit_->currentData().toInt());
    }

    void onState(const QJsonObject& state) {
        lastState_ = state;
        const QJsonArray processes = state.value(QStringLiteral("processes")).toArray();
        const int running = state.value(QStringLiteral("runningCount")).toInt();
        const int total = state.value(QStringLiteral("processCount")).toInt();
        int bad = 0;
        for (const QJsonValue& value : processes) {
            const QJsonObject p = value.toObject();
            const QString st = p.value(QStringLiteral("state")).toString();
            const QString health = p.value(QStringLiteral("health")).toString();
            const QString probe = p.value(QStringLiteral("probeType")).toString();
            if (st == QLatin1String("stopped") || health == QLatin1String("unhealthy") ||
                (st == QLatin1String("running") && health == QLatin1String("unknown") &&
                 probe != QLatin1String("none"))) {
                ++bad;
            }
        }
        statusLabel_->setText(
            QStringLiteral("进程 %1/%2 运行中 · 停止/异常 %3 · Web %4")
                .arg(running).arg(total).arg(bad).arg(webUrl_));
        const QString level = bad > 0 ? QStringLiteral("warn") : QStringLiteral("healthy");
        trayIcon_->setIcon(makeTrayIcon(level));
        trayIcon_->setToolTip(QStringLiteral("SharePanel 守护进程\n运行中 %1/%2，异常 %3\n%4")
                                  .arg(running).arg(total).arg(bad).arg(webUrl_));
        traySummaryAction_->setText(QStringLiteral("运行中 %1/%2 · 停止/异常 %3")
                                        .arg(running).arg(total).arg(bad));

        QStringList names;
        for (const QJsonValue& value : processes) {
            names << value.toObject().value(QStringLiteral("name")).toString();
        }
        const QString previousLog = logProcess_->currentData().toString();
        logProcess_->blockSignals(true);
        logProcess_->clear();
        for (const QString& name : names) {
            logProcess_->addItem(name, name);
        }
        const int logIndex = logProcess_->findData(previousLog);
        logProcess_->setCurrentIndex(logIndex >= 0 ? logIndex : 0);
        logProcess_->blockSignals(false);

        const QString previousSelection = selectedName_;
        table_->blockSignals(true);
        table_->setRowCount(processes.size());
        for (int row = 0; row < processes.size(); ++row) {
            const QJsonObject p = processes.at(row).toObject();
            const QString name = p.value(QStringLiteral("name")).toString();
            const QString st = p.value(QStringLiteral("state")).toString();
            const bool active = isActiveState(st);
            const QStringList args = p.value(QStringLiteral("arguments")).toArray()
                                         .toVariantList().isEmpty()
                                         ? QStringList()
                                         : [&]() {
                                               QStringList list;
                                               for (const QJsonValue& a :
                                                    p.value(QStringLiteral("arguments")).toArray()) {
                                                   list << a.toString();
                                               }
                                               return list;
                                           }();
            const QString command = p.value(QStringLiteral("command")).toString() +
                                    (args.isEmpty() ? QString() : QLatin1Char(' ') + args.join(QLatin1Char(' ')));

            const QString displayName = p.value(QStringLiteral("displayName")).toString();
            auto* nameItem = new QTableWidgetItem(displayName.isEmpty() ? name : displayName);
            nameItem->setData(Qt::UserRole, name);
            table_->setItem(row, 0, nameItem);
            table_->setItem(row, 1, new QTableWidgetItem(name));
            const QString webUrl = p.value(QStringLiteral("webUrl")).toString();
            auto* webItem = new QTableWidgetItem(webUrl.isEmpty() ? QStringLiteral("-") : webUrl);
            webItem->setToolTip(webUrl);
            table_->setItem(row, 2, webItem);
            table_->setItem(row, 3, new QTableWidgetItem(onlineText(p)));
            table_->setItem(row, 4, new QTableWidgetItem(stateText(st)));
            table_->setItem(row, 5, new QTableWidgetItem(healthText(
                p.value(QStringLiteral("health")).toString())));
            table_->setItem(row, 6, new QTableWidgetItem(
                p.value(QStringLiteral("pid")).toVariant().toString()));
            table_->setItem(row, 7, new QTableWidgetItem(startedText(
                p.value(QStringLiteral("startedAtMs")).toVariant().toLongLong())));
            table_->setItem(row, 8, new QTableWidgetItem(
                QString::number(p.value(QStringLiteral("restarts")).toInt())));
            table_->setItem(row, 9, new QTableWidgetItem(
                QString::number(p.value(QStringLiteral("lastExitCode")).toInt())));
            table_->setItem(row, 10, new QTableWidgetItem(
                QStringLiteral("%1 / %2\n%3")
                    .arg(p.value(QStringLiteral("probeType")).toString(),
                         p.value(QStringLiteral("autostart")).toBool()
                             ? QStringLiteral("自动")
                             : QStringLiteral("手动"),
                         p.value(QStringLiteral("shutdownCapable")).toBool()
                             ? QStringLiteral("退出指令通道已连接")
                             : QStringLiteral("退出指令通道未连接"),
                         p.value(QStringLiteral("uiCapable")).toBool()
                             ? (p.value(QStringLiteral("uiVisible")).toBool()
                                    ? QStringLiteral("UI 显示")
                                    : QStringLiteral("UI 隐藏"))
                             : QStringLiteral("无桌面 UI"))));
            auto* cmdItem = new QTableWidgetItem(command);
            cmdItem->setToolTip(command);
            table_->setItem(row, 11, cmdItem);

            auto* actions = new QWidget(table_);
            auto* layout = new QHBoxLayout(actions);
            layout->setContentsMargins(2, 2, 2, 2);
            layout->setSpacing(4);
            auto* startBtn = new QPushButton(QStringLiteral("启动"), actions);
            auto* shutdownBtn = new QPushButton(QStringLiteral("退出(指令)"), actions);
            auto* restartBtn = new QPushButton(QStringLiteral("重启"), actions);
            auto* killBtn = new QPushButton(QStringLiteral("强杀(kill)"), actions);
            const bool uiCapable = p.value(QStringLiteral("uiCapable")).toBool();
            const bool uiVisible = p.value(QStringLiteral("uiVisible")).toBool(true);
            auto* showUiBtn = new QPushButton(QStringLiteral("显示 UI"), actions);
            auto* hideUiBtn = new QPushButton(QStringLiteral("隐藏 UI"), actions);
            startBtn->setEnabled(!active);
            shutdownBtn->setEnabled(active);
            killBtn->setEnabled(active);
            showUiBtn->setEnabled(active && uiCapable && !uiVisible);
            hideUiBtn->setEnabled(active && uiCapable && uiVisible);
            connect(startBtn, &QPushButton::clicked, this,
                    [this, name]() { client_->postAction(QStringLiteral("start"), name); });
            connect(shutdownBtn, &QPushButton::clicked, this,
                    [this, name]() { client_->postAction(QStringLiteral("shutdown"), name); });
            connect(restartBtn, &QPushButton::clicked, this,
                    [this, name]() { client_->postAction(QStringLiteral("restart"), name); });
            connect(killBtn, &QPushButton::clicked, this,
                    [this, name]() { client_->postAction(QStringLiteral("kill"), name); });
            connect(showUiBtn, &QPushButton::clicked, this,
                    [this, name]() { client_->postUiVisibility(true, name); });
            connect(hideUiBtn, &QPushButton::clicked, this,
                    [this, name]() { client_->postUiVisibility(false, name); });
            layout->addWidget(startBtn);
            layout->addWidget(shutdownBtn);
            layout->addWidget(restartBtn);
            layout->addWidget(killBtn);
            layout->addWidget(showUiBtn);
            layout->addWidget(hideUiBtn);
            table_->setCellWidget(row, 12, actions);
        }
        table_->blockSignals(false);
        int selectionRow = -1;
        for (int row = 0; row < processes.size(); ++row) {
            if (table_->item(row, 0)->data(Qt::UserRole).toString() == previousSelection) {
                selectionRow = row;
                break;
            }
        }
        if (selectionRow >= 0) {
            table_->selectRow(selectionRow);
        } else if (processes.size() > 0) {
            table_->selectRow(0);
            selectedName_ = table_->item(0, 0)->data(Qt::UserRole).toString();
        }
        refreshLogs();
    }

    void onLogs(const QJsonArray& logs, const QString& name) {
        if (name != logProcess_->currentData().toString()) {
            return;
        }
        QString text;
        for (const QJsonValue& value : logs) {
            const QJsonObject entry = value.toObject();
            const QString object = entry.value(QStringLiteral("object")).toString();
            text += QStringLiteral("[%1] [%2]%3 [%4] [%5] %6\n")
                        .arg(entry.value(QStringLiteral("timestamp")).toString(),
                             entry.value(QStringLiteral("server")).toString(),
                             object.isEmpty() ? QString() : QStringLiteral(" [") + object + QLatin1Char(']'),
                             entry.value(QStringLiteral("event")).toString(),
                             entry.value(QStringLiteral("type")).toString(),
                             entry.value(QStringLiteral("message")).toString());
        }
        logView_->setPlainText(text.isEmpty() ? QStringLiteral("暂无日志")
                                              : text.trimmed());
    }

    SupervisorClient* client_;
    QString webUrl_;
    int selfTestMs_ = 0;
    QJsonObject lastState_;
    QString selectedName_;
    QTimer timer_;
    QLabel* statusLabel_ = nullptr;
    QTableWidget* table_ = nullptr;
    QComboBox* logProcess_ = nullptr;
    QComboBox* logLimit_ = nullptr;
    QPlainTextEdit* logView_ = nullptr;
    QSystemTrayIcon* trayIcon_ = nullptr;
    QAction* traySummaryAction_ = nullptr;
};

} // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("SharePanel"));
    QApplication::setApplicationName(QStringLiteral("sharepanel-supervisor-ui"));
    QApplication::setApplicationVersion(QStringLiteral("2.0.0"));
    QApplication::setQuitOnLastWindowClosed(false);

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("SharePanel Supervisor tray UI and process console"));
    parser.addHelpOption();
    parser.addVersionOption();
    sc::addSoftwareWatchdogOptions(parser);
    parser.addOption({QStringLiteral("host"), QStringLiteral("Supervisor Web host"),
                      QStringLiteral("host"), QStringLiteral("127.0.0.1")});
    parser.addOption({QStringLiteral("port"), QStringLiteral("Supervisor Web port"),
                      QStringLiteral("port"), QStringLiteral("19620")});
    parser.addOption({QStringLiteral("interval-ms"), QStringLiteral("Auto refresh interval"),
                      QStringLiteral("ms"), QStringLiteral("2000")});
    parser.addOption({QStringLiteral("minimize"),
                      QStringLiteral("Start minimized in the system tray")});
    parser.addOption({QStringLiteral("self-test-ms"),
                      QStringLiteral("Exit after N ms printing UI_READY (smoke test)"),
                      QStringLiteral("ms"), QStringLiteral("0")});
    parser.process(app);

    bool portOk = false;
    const quint16 port = static_cast<quint16>(parser.value(QStringLiteral("port")).toUInt(&portOk));
    if (!portOk || port == 0) {
        std::cerr << "invalid --port\n";
        return 2;
    }
    const int intervalMs = std::max(500, parser.value(QStringLiteral("interval-ms")).toInt());
    const int selfTestMs = std::max(0, parser.value(QStringLiteral("self-test-ms")).toInt());

    SupervisorClient client(parser.value(QStringLiteral("host")), port);
    SupervisorUiWindow window(&client, parser.value(QStringLiteral("host")), port,
                              intervalMs, parser.isSet(QStringLiteral("minimize")),
                              selfTestMs);
    auto watchdog = sc::startSoftwareWatchdog(
        parser, QStringLiteral("守护进程任务托盘"), &app);
    return app.exec();
}

#include "main.moc"
