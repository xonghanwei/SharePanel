#include <QApplication>
#include <QCommandLineParser>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QMainWindow>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <cstdio>
#include <memory>

#include "SharePanel/Runtime/SoftwareWatchdog.h"
#include "SharePanel/Supervisor/SupervisorControl.h"

namespace {

class GroupManagementUi final : public QMainWindow {
    Q_OBJECT
public:
    GroupManagementUi(const QString& host, quint16 port, QWidget* parent = nullptr)
        : QMainWindow(parent), host_(host), port_(port) {
        setWindowTitle(QStringLiteral("SharePanel 分组服务器管理平台"));
        resize(1200, 740);

        auto* central = new QWidget(this);
        setCentralWidget(central);
        auto* root = new QVBoxLayout(central);

        auto* header = new QHBoxLayout();
        titleLabel_ = new QLabel(QStringLiteral("SharePanel 分组服务器管理平台"), this);
        titleLabel_->setStyleSheet(QStringLiteral("font-size:15px;font-weight:600"));
        groupsLabel_ = new QLabel(QStringLiteral("groups=0/0"), this);
        statusLabel_ = new QLabel(QStringLiteral("连接中"), this);
        auto* refreshButton = new QPushButton(QStringLiteral("刷新"), this);
        auto* clearButton = new QPushButton(QStringLiteral("清空日志"), this);
        header->addWidget(titleLabel_);
        header->addStretch(1);
        header->addWidget(groupsLabel_);
        header->addWidget(statusLabel_);
        header->addWidget(refreshButton);
        header->addWidget(clearButton);
        root->addLayout(header);

        auto* body = new QHBoxLayout();
        body->addWidget(buildLeftPanel(), 1);
        body->addWidget(buildCenterPanel(), 2);
        body->addWidget(buildRightPanel(), 1);
        root->addLayout(body, 1);

        connect(refreshButton, &QPushButton::clicked, this, &GroupManagementUi::refresh);
        connect(clearButton, &QPushButton::clicked, this, &GroupManagementUi::clearLogs);
        connect(groupList_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
            selectedGroupId_ = item->data(Qt::UserRole).toUInt();
            renderDetail();
        });

        timer_ = new QTimer(this);
        connect(timer_, &QTimer::timeout, this, &GroupManagementUi::refresh);
        timer_->start(1500);
        refresh();
    }

    int requests() const { return requests_; }
    int groupCount() const { return groups_.size(); }

private:
    QWidget* buildLeftPanel() {
        auto* panel = new QWidget(this);
        auto* layout = new QVBoxLayout(panel);
        layout->addWidget(new QLabel(QStringLiteral("分组列表"), this));
        groupList_ = new QListWidget(this);
        layout->addWidget(groupList_, 1);
        configLabel_ = new QLabel(this);
        configLabel_->setWordWrap(true);
        layout->addWidget(configLabel_);
        return panel;
    }

    QWidget* buildCenterPanel() {
        auto* panel = new QWidget(this);
        auto* layout = new QVBoxLayout(panel);
        layout->addWidget(new QLabel(QStringLiteral("分组详情与运行状态"), this));
        detail_ = new QTableWidget(0, 2, this);
        detail_->horizontalHeader()->setStretchLastSection(true);
        detail_->horizontalHeader()->hide();
        detail_->verticalHeader()->hide();
        detail_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        layout->addWidget(detail_, 1);
        return panel;
    }

    QWidget* buildRightPanel() {
        auto* panel = new QWidget(this);
        auto* layout = new QVBoxLayout(panel);
        logTitle_ = new QLabel(QStringLiteral("运行日志 (0)"), this);
        layout->addWidget(logTitle_);
        logs_ = new QPlainTextEdit(this);
        logs_->setReadOnly(true);
        logs_->setMaximumBlockCount(1000);
        layout->addWidget(logs_, 1);
        return panel;
    }

    void get(const QString& path, std::function<void(const QJsonObject&, const QJsonArray&)> handler) {
        QUrl url(QStringLiteral("http://%1:%2%3").arg(host_).arg(port_).arg(path));
        QNetworkRequest request(url);
        QNetworkReply* reply = nam_.get(request);
        ++requests_;
        connect(reply, &QNetworkReply::finished, this, [this, reply, handler]() {
            const QByteArray body = reply->readAll();
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) {
                statusLabel_->setText(QStringLiteral("API 错误"));
                return;
            }
            const QJsonDocument doc = QJsonDocument::fromJson(body);
            if (doc.isObject()) handler(doc.object(), QJsonArray{});
            else if (doc.isArray()) handler(QJsonObject{}, doc.array());
        });
    }

    void refresh() {
        get(QStringLiteral("/api/state"), [this](const QJsonObject& state, const QJsonArray&) {
            titleLabel_->setText(QStringLiteral("SharePanel 分组服务器管理平台 · ") +
                                 state.value(QStringLiteral("instanceName")).toString());
            groupsLabel_->setText(QStringLiteral("groups=%1/%2 (上限 %3)")
                                      .arg(state.value(QStringLiteral("ready")).toInt())
                                      .arg(state.value(QStringLiteral("groups")).toInt())
                                      .arg(state.value(QStringLiteral("maxGroups")).toInt()));
            statusLabel_->setText(QStringLiteral("Web API 已连接"));
            configLabel_->setText(state.value(QStringLiteral("configPath")).toString());
        });
        get(QStringLiteral("/api/groups"), [this](const QJsonObject&, const QJsonArray& array) {
            groups_ = array;
            if (selectedGroupId_ == 0 && !groups_.isEmpty()) {
                selectedGroupId_ = groups_.first().toObject()
                                       .value(QStringLiteral("groupId")).toVariant().toUInt();
            }
            renderList();
            renderDetail();
        });
        get(QStringLiteral("/api/logs?limit=200"), [this](const QJsonObject& obj, const QJsonArray&) {
            const QJsonArray entries = obj.value(QStringLiteral("entries")).toArray();
            logTitle_->setText(QStringLiteral("运行日志 (%1)").arg(entries.size()));
            QStringList lines;
            for (const QJsonValue& item : entries) {
                const QJsonObject entry = item.toObject();
                lines.append(QStringLiteral("[%1] [%2] %3")
                                 .arg(entry.value(QStringLiteral("time")).toString(),
                                      entry.value(QStringLiteral("source")).toString(),
                                      entry.value(QStringLiteral("message")).toString()));
            }
            logs_->setPlainText(lines.join(QLatin1Char('\n')));
        });
    }

    void renderList() {
        groupList_->clear();
        for (const QJsonValue& item : groups_) {
            const QJsonObject group = item.toObject();
            const auto id = group.value(QStringLiteral("groupId")).toVariant().toUInt();
            const QString name = group.value(QStringLiteral("name")).toString();
            const bool ready = group.value(QStringLiteral("ready")).toBool();
            auto* entry = new QListWidgetItem(QStringLiteral("%1 (%2)  %3")
                                                  .arg(name).arg(id)
                                                  .arg(ready ? QStringLiteral("READY")
                                                             : QStringLiteral("STOPPED")));
            entry->setData(Qt::UserRole, id);
            groupList_->addItem(entry);
        }
    }

    void renderDetail() {
        QJsonObject group;
        for (const QJsonValue& item : groups_) {
            const QJsonObject candidate = item.toObject();
            if (candidate.value(QStringLiteral("groupId")).toVariant().toUInt() == selectedGroupId_) {
                group = candidate;
                break;
            }
        }
        if (group.isEmpty() && !groups_.isEmpty()) group = groups_.first().toObject();
        const QJsonObject stats = group.value(QStringLiteral("stats")).toObject();
        const QJsonObject uplink = group.value(QStringLiteral("uplinkEnabled")).toBool()
                                       ? QJsonObject{}
                                       : QJsonObject{};
        Q_UNUSED(uplink);
        QStringList keys;
        QStringList values;
        keys << QStringLiteral("分组 ID / 名称") << QStringLiteral("运行状态")
             << QStringLiteral("成员接入端口") << QStringLiteral("调度令牌")
             << QStringLiteral("数据库") << QStringLiteral("上层服务器")
             << QStringLiteral("管理端提升") << QStringLiteral("上报客户端地址")
             << QStringLiteral("在线连接 / 成员")
             << QStringLiteral("上联状态")
             << QStringLiteral("组内投递 / 失败")
             << QStringLiteral("上联发布 / 拒绝 / 失败");
        values << QStringLiteral("%1 / %2").arg(
                      group.value(QStringLiteral("groupId")).toVariant().toString(),
                      group.value(QStringLiteral("name")).toString())
               << (group.value(QStringLiteral("ready")).toBool()
                       ? QStringLiteral("READY")
                       : group.value(QStringLiteral("error")).toString().isEmpty()
                             ? QStringLiteral("STOPPED")
                             : group.value(QStringLiteral("error")).toString())
               << group.value(QStringLiteral("clientPort")).toVariant().toString()
               << group.value(QStringLiteral("dispatchToken")).toString()
               << QStringLiteral("%1 : %2").arg(group.value(QStringLiteral("dbDriver")).toString(),
                                                group.value(QStringLiteral("db")).toString())
               << QStringLiteral("%1:%2 (%3 / %4)")
                      .arg(group.value(QStringLiteral("centerHost")).toString(),
                           group.value(QStringLiteral("centerPort")).toVariant().toString(),
                           group.value(QStringLiteral("centerAccount")).toString(),
                           group.value(QStringLiteral("centerGuid")).toString())
               << (group.value(QStringLiteral("managementPromotion")).toBool()
                       ? QStringLiteral("启用") : QStringLiteral("关闭"))
               << group.value(QStringLiteral("clientHost")).toString()
               << QStringLiteral("%1 / %2 (上限 %3)")
                      .arg(stats.value(QStringLiteral("clientCount")).toVariant().toString(),
                           stats.value(QStringLiteral("memberCount")).toVariant().toString(),
                           stats.value(QStringLiteral("maxClientCount")).toVariant().toString())
               << (stats.value(QStringLiteral("uplinkConnected")).toBool()
                       ? QStringLiteral("已连接") : QStringLiteral("未连接"))
               << QStringLiteral("%1 / %2")
                      .arg(stats.value(QStringLiteral("groupDeliveries")).toVariant().toString(),
                           stats.value(QStringLiteral("groupDeliveryFailures")).toVariant().toString())
               << QStringLiteral("%1 / %2 / %3")
                      .arg(stats.value(QStringLiteral("uplinkPublished")).toVariant().toString(),
                           stats.value(QStringLiteral("uplinkRejected")).toVariant().toString(),
                           stats.value(QStringLiteral("uplinkFailed")).toVariant().toString());

        detail_->setRowCount(keys.size());
        detail_->setColumnCount(2);
        for (int i = 0; i < keys.size(); ++i) {
            detail_->setItem(i, 0, new QTableWidgetItem(keys.at(i)));
            detail_->setItem(i, 1, new QTableWidgetItem(values.at(i)));
        }
        detail_->resizeColumnsToContents();
    }

    void clearLogs() {
        QNetworkRequest request(QUrl(QStringLiteral("http://%1:%2/api/logs/clear")
                                         .arg(host_).arg(port_)));
        QNetworkReply* reply = nam_.post(request, QByteArray());
        ++requests_;
        connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
    }

    QString host_;
    quint16 port_;
    QNetworkAccessManager nam_;
    QTimer* timer_ = nullptr;
    QLabel* titleLabel_ = nullptr;
    QLabel* groupsLabel_ = nullptr;
    QLabel* statusLabel_ = nullptr;
    QLabel* configLabel_ = nullptr;
    QLabel* logTitle_ = nullptr;
    QListWidget* groupList_ = nullptr;
    QTableWidget* detail_ = nullptr;
    QPlainTextEdit* logs_ = nullptr;
    QJsonArray groups_;
    quint32 selectedGroupId_ = 0;
    int requests_ = 0;
};

} // namespace

#include "main.moc"

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("group-management-ui"));
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("SharePanel Group Server Desktop UI"));
    parser.addHelpOption();
    sc::addSoftwareWatchdogOptions(parser);
    parser.addOptions({
        {QStringLiteral("host"), QStringLiteral("Management Web host"),
         QStringLiteral("host"), QStringLiteral("127.0.0.1")},
        {QStringLiteral("port"), QStringLiteral("Management Web port"),
         QStringLiteral("port"), QStringLiteral("19612")},
        {QStringLiteral("self-test-ms"),
         QStringLiteral("Print UI_READY and exit after N milliseconds (0 = run normally)"),
         QStringLiteral("ms"), QStringLiteral("0")},
    });
    parser.process(app);

    const QString host = parser.value(QStringLiteral("host"));
    const int port = parser.value(QStringLiteral("port")).toInt();
    const int selfTestMs = parser.value(QStringLiteral("self-test-ms")).toInt();
    if (port <= 0 || port > 65535) {
        std::fprintf(stderr, "invalid --port\n");
        return 2;
    }

    GroupManagementUi ui(host, static_cast<quint16>(port));
    sc::supervisor::SupervisorControl::attach(
        app, {}, [&ui](bool visible) {
            ui.setVisible(visible);
            std::printf("[group-ui] SUPERVISOR_UI_VISIBILITY visible=%d\n",
                        visible ? 1 : 0);
            std::fflush(stdout);
        });
    ui.show();
    if (selfTestMs > 0) {
        QTimer::singleShot(selfTestMs, &app, [&app, &ui, host, port]() {
            std::printf("UI_READY host=%s port=%d requests=%d groups=%d\n",
                        host.toUtf8().constData(), port, ui.requests(), ui.groupCount());
            std::fflush(stdout);
            app.exit(0);
        });
    }
    auto watchdog = sc::startSoftwareWatchdog(
        parser, QStringLiteral("分组通讯转接服务器桌面界面"), &app);
    return app.exec();
}
