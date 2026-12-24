#include "AccessConsoleTab.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLabel>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QTabWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTextCursor>
#include <QTimer>
#include <QVBoxLayout>

namespace {

QTableWidget* makeTable(const QStringList& headers, int stretchColumn) {
    auto* table = new QTableWidget();
    table->setObjectName(QStringLiteral("DataTable"));
    table->setColumnCount(headers.size());
    table->setHorizontalHeaderLabels(headers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->verticalHeader()->setVisible(false);
    table->horizontalHeader()->setStretchLastSection(false);
    table->horizontalHeader()->setSectionResizeMode(stretchColumn, QHeaderView::Stretch);
    table->setAlternatingRowColors(true);
    return table;
}

void setCell(QTableWidget* table, int row, int column, const QString& text) {
    auto* item = new QTableWidgetItem(text);
    item->setToolTip(text);
    table->setItem(row, column, item);
}

} // namespace

AccessConsoleTab::AccessConsoleTab(QWidget* parent)
    : QWidget(parent),
      endpoint_(QStringLiteral("http://127.0.0.1:18080/")) {
    network_.setCookieJar(new QNetworkCookieJar(&network_));
    buildUi();
    refreshTimer_ = new QTimer(this);
    refreshTimer_->setInterval(5000);
    connect(refreshTimer_, &QTimer::timeout, this, [this]() {
        if (isVisible()) {
            refresh();
        }
    });
}

QString AccessConsoleTab::statusText() const {
    return statusLabel_ ? statusLabel_->text() : QString();
}

void AccessConsoleTab::setEndpoint(const QUrl& url) {
    endpoint_ = url;
    authenticated_ = false;
    network_.cookieJar()->setCookiesFromUrl(QList<QNetworkCookie>(), endpoint_);
    if (openWebButton_) {
        openWebButton_->setToolTip(endpoint_.toString());
    }
    if (summaryLabel_) {
        summaryLabel_->setText(QStringLiteral("接入服务器 Web：%1").arg(endpoint_.toString()));
    }
}

void AccessConsoleTab::setCredentials(const QString& account, const QString& password) {
    account_ = account;
    password_ = password;
    authenticated_ = false;
}

void AccessConsoleTab::buildUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(16, 12, 16, 12);
    root->setSpacing(10);

    auto* toolbar = new QHBoxLayout();
    toolbar->setSpacing(10);
    summaryLabel_ = new QLabel(QStringLiteral("接入服务器 Web：%1").arg(endpoint_.toString()));
    summaryLabel_->setObjectName(QStringLiteral("HintLabel"));
    openWebButton_ = new QPushButton(QStringLiteral("打开接入服务器 Web"));
    refreshButton_ = new QPushButton(QStringLiteral("刷新聚合监控"));
    toolbar->addWidget(summaryLabel_, 1);
    toolbar->addWidget(openWebButton_);
    toolbar->addWidget(refreshButton_);
    root->addLayout(toolbar);

    auto* tabs = new QTabWidget();
    tabs->setDocumentMode(true);

    // 1. Online clients
    clientsTable_ = makeTable(
        {QStringLiteral("名称 / guid"), QStringLiteral("分组"), QStringLiteral("角色"),
         QStringLiteral("主/从"), QStringLiteral("类型"), QStringLiteral("传输 / 地址"),
         QStringLiteral("最近活跃")}, 0);
    tabs->addTab(clientsTable_, QStringLiteral("在线客户端"));

    // 2. Online / offline events
    eventsView_ = new QPlainTextEdit();
    eventsView_->setReadOnly(true);
    eventsView_->setPlaceholderText(QStringLiteral("客户端与服务器上下线事件"));
    tabs->addTab(eventsView_, QStringLiteral("上下线事件"));

    // 3. Server Web/UI links
    linksTable_ = makeTable(
        {QStringLiteral("服务器"), QStringLiteral("类别"), QStringLiteral("Web 端口"),
         QStringLiteral("状态"), QStringLiteral("说明"), QStringLiteral("入口")}, 4);
    tabs->addTab(linksTable_, QStringLiteral("服务器 Web / UI 入口"));

    // 4. Supervised processes
    processesTable_ = makeTable(
        {QStringLiteral("进程名"), QStringLiteral("状态 / 健康"), QStringLiteral("PID"),
         QStringLiteral("重启"), QStringLiteral("退出通道"), QStringLiteral("操作")}, 0);
    tabs->addTab(processesTable_, QStringLiteral("进程启停"));

    root->addWidget(tabs, 1);

    statusLabel_ = new QLabel(QStringLiteral("连接数据库后自动同步接入服务器聚合监控"));
    statusLabel_->setObjectName(QStringLiteral("HintLabel"));
    root->addWidget(statusLabel_);

    connect(openWebButton_, &QPushButton::clicked, this,
            [this]() { QDesktopServices::openUrl(endpoint_); });
    connect(refreshButton_, &QPushButton::clicked, this, [this]() { refresh(); });
    connect(linksTable_, &QTableWidget::cellDoubleClicked, this, [this](int row, int column) {
        if (column == 5) {
            launchDesktopUi(row);
        }
    });
    connect(processesTable_, &QTableWidget::cellClicked, this, [this](int row, int column) {
        if (column != 5) {
            return;
        }
        auto* button = qobject_cast<QPushButton*>(processesTable_->cellWidget(row, column));
        if (!button) {
            return;
        }
        const QString action = button->property("action").toString();
        const QString name = button->property("process").toString();
        if (action.isEmpty() || name.isEmpty()) {
            return;
        }
        postJson(QStringLiteral("/api/process/action"),
                 QJsonObject{{QStringLiteral("action"), action},
                             {QStringLiteral("name"), name}},
                 [this, name, action](const QJsonObject& reply, bool ok) {
                     if (ok) {
                         setStatus(QStringLiteral("已提交 %1：%2").arg(name, action));
                         QTimer::singleShot(600, this, &AccessConsoleTab::refresh);
                     } else {
                         setStatus(reply.value(QStringLiteral("error")).toString(), true);
                     }
                 });
    });
}

void AccessConsoleTab::setStatus(const QString& text, bool error) {
    if (!statusLabel_) {
        return;
    }
    statusLabel_->setText(text);
    statusLabel_->setProperty("warning", error);
    statusLabel_->style()->unpolish(statusLabel_);
    statusLabel_->style()->polish(statusLabel_);
}

void AccessConsoleTab::refresh() {
    if (account_.isEmpty() || password_.isEmpty()) {
        setStatus(QStringLiteral("请先在上方连接数据库并输入超级管理员账号/密码"));
        return;
    }
    ensureLoggedIn([this]() {
        loadClients();
        loadEvents();
        loadLinks();
        loadProcesses();
    });
}

void AccessConsoleTab::ensureLoggedIn(const std::function<void()>& onReady) {
    if (authenticated_) {
        onReady();
        return;
    }
    QNetworkRequest request(endpoint_.resolved(QUrl(QStringLiteral("/api/login"))));
    request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    request.setRawHeader("Accept", "application/json");
    QNetworkReply* reply = network_.post(
        request, QJsonDocument(QJsonObject{{QStringLiteral("account"), account_},
                                           {QStringLiteral("password"), password_}})
                     .toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, onReady]() {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        reply->deleteLater();
        if (status != 200) {
            setStatus(QStringLiteral("接入服务器 Web 登录失败（HTTP %1），请检查地址与超级管理员密码").arg(status), true);
            return;
        }
        QJsonParseError error;
        const QJsonObject object = QJsonDocument::fromJson(data, &error).object();
        if (error.error != QJsonParseError::NoError || !object.value(QStringLiteral("ok")).toBool()) {
            setStatus(QStringLiteral("接入服务器 Web 登录响应无效"), true);
            return;
        }
        authenticated_ = true;
        onReady();
    });
}

void AccessConsoleTab::requestJson(
    const QString& path, const std::function<void(const QJsonObject&)>& onSuccess) {
    QNetworkRequest request(endpoint_.resolved(QUrl(path)));
    request.setRawHeader("Accept", "application/json");
    QNetworkReply* reply = network_.get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, path, onSuccess]() {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        reply->deleteLater();
        if (status == 401) {
            authenticated_ = false;
            setStatus(QStringLiteral("接入服务器 Web 会话已失效"), true);
            return;
        }
        QJsonParseError error;
        const QJsonDocument doc = QJsonDocument::fromJson(data, &error);
        if (status != 200 || error.error != QJsonParseError::NoError || !doc.isObject()) {
            setStatus(QStringLiteral("请求 %1 失败（HTTP %2）").arg(path).arg(status), true);
            return;
        }
        const QJsonObject object = doc.object();
        if (!object.value(QStringLiteral("ok")).toBool()) {
            setStatus(object.value(QStringLiteral("error")).toString(), true);
            return;
        }
        onSuccess(object);
    });
}

void AccessConsoleTab::postJson(
    const QString& path, const QJsonObject& body,
    const std::function<void(const QJsonObject&, bool)>& onDone) {
    ensureLoggedIn([this, path, body, onDone]() {
        QNetworkRequest request(endpoint_.resolved(QUrl(path)));
        request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        request.setRawHeader("Accept", "application/json");
        QNetworkReply* reply = network_.post(
            request, QJsonDocument(body).toJson(QJsonDocument::Compact));
        connect(reply, &QNetworkReply::finished, this, [reply, onDone]() {
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray data = reply->readAll();
            reply->deleteLater();
            QJsonParseError error;
            const QJsonDocument doc = QJsonDocument::fromJson(data, &error);
            if (error.error != QJsonParseError::NoError || !doc.isObject()) {
                onDone(QJsonObject{{QStringLiteral("error"),
                                    QStringLiteral("HTTP %1").arg(status)}}, false);
                return;
            }
            onDone(doc.object(), status == 200 && doc.object().value(QStringLiteral("ok")).toBool());
        });
    });
}

void AccessConsoleTab::loadClients() {
    requestJson(QStringLiteral("/api/clients"), [this](const QJsonObject& object) {
        const QJsonArray clients = object.value(QStringLiteral("clients")).toArray();
        const int count = object.value(QStringLiteral("onlineCount")).toInt(clients.size());
        clientsTable_->setRowCount(clients.size());
        for (int i = 0; i < clients.size(); ++i) {
            const QJsonObject c = clients.at(i).toObject();
            const QString name = c.value(QStringLiteral("alias")).toString();
            const QString display = name.isEmpty() ? c.value(QStringLiteral("name")).toString() : name;
            setCell(clientsTable_, i, 0,
                    QStringLiteral("%1 (%2)").arg(display, c.value(QStringLiteral("guid")).toString()));
            setCell(clientsTable_, i, 1,
                    QStringLiteral("#%1 %2").arg(c.value(QStringLiteral("groupId")).toInt())
                        .arg(c.value(QStringLiteral("groupName")).toString()));
            setCell(clientsTable_, i, 2, c.value(QStringLiteral("roleName")).toString());
            setCell(clientsTable_, i, 3, c.value(QStringLiteral("primary")).toBool()
                                             ? QStringLiteral("主") : QStringLiteral("从"));
            setCell(clientsTable_, i, 4,
                    c.value(QStringLiteral("kind")).toString() == QLatin1String("server-management")
                        ? QStringLiteral("管理端") : QStringLiteral("客户端"));
            setCell(clientsTable_, i, 5,
                    QStringLiteral("%1 %2").arg(c.value(QStringLiteral("transport")).toString(),
                                                c.value(QStringLiteral("transportAddress")).toString()));
            const qint64 seenUs = static_cast<qint64>(c.value(QStringLiteral("lastSeenUs")).toDouble());
            setCell(clientsTable_, i, 6,
                    seenUs > 0 ? QDateTime::fromMSecsSinceEpoch(seenUs / 1000).toString(QStringLiteral("HH:mm:ss"))
                               : QString());
        }
        setStatus(QStringLiteral("在线客户端 %1 个").arg(count));
    });
}

void AccessConsoleTab::loadEvents() {
    requestJson(QStringLiteral("/api/events?limit=200"), [this](const QJsonObject& object) {
        const QJsonArray events = object.value(QStringLiteral("events")).toArray();
        QStringList lines;
        for (int i = events.size() - 1; i >= 0; --i) {
            const QJsonObject e = events.at(i).toObject();
            lines << QStringLiteral("[%1] %2 %3 %4 %5 — %6")
                         .arg(e.value(QStringLiteral("kind")).toString(),
                              e.value(QStringLiteral("ts")).toString(),
                              e.value(QStringLiteral("source")).toString(),
                              e.value(QStringLiteral("actor")).toString(),
                              e.value(QStringLiteral("name")).toString(),
                              e.value(QStringLiteral("detail")).toString());
        }
        eventsView_->setPlainText(lines.isEmpty()
                                      ? QStringLiteral("暂无上下线事件")
                                      : lines.join(QLatin1Char('\n')));
        QTextCursor cursor = eventsView_->textCursor();
        cursor.movePosition(QTextCursor::End);
        eventsView_->setTextCursor(cursor);
    });
}

void AccessConsoleTab::loadLinks() {
    requestJson(QStringLiteral("/api/links"), [this](const QJsonObject& object) {
        const QJsonArray servers = object.value(QStringLiteral("servers")).toArray();
        linksTable_->setRowCount(servers.size());
        links_ = QJsonArray();
        for (int i = 0; i < servers.size(); ++i) {
            const QJsonObject s = servers.at(i).toObject();
            links_.append(s);
            setCell(linksTable_, i, 0, s.value(QStringLiteral("name")).toString());
            setCell(linksTable_, i, 1, s.value(QStringLiteral("category")).toString());
            setCell(linksTable_, i, 2, QString::number(s.value(QStringLiteral("webPort")).toInt()));
            setCell(linksTable_, i, 3, s.value(QStringLiteral("healthy")).toBool()
                                           ? QStringLiteral("在线") : QStringLiteral("离线"));
            setCell(linksTable_, i, 4, s.value(QStringLiteral("description")).toString());

            auto* actions = new QWidget(linksTable_);
            auto* layout = new QHBoxLayout(actions);
            layout->setContentsMargins(4, 2, 4, 2);
            layout->setSpacing(6);
            const QString webUrl = s.value(QStringLiteral("webUrl")).toString();
            const QString uiUrl = s.value(QStringLiteral("uiUrl")).toString();
            if (!webUrl.isEmpty()) {
                auto* webButton = new QPushButton(QStringLiteral("Web"), actions);
                webButton->setProperty("url", webUrl);
                connect(webButton, &QPushButton::clicked, this,
                        [webUrl]() { QDesktopServices::openUrl(QUrl(webUrl)); });
                layout->addWidget(webButton);
            }
            if (!uiUrl.isEmpty()) {
                auto* uiButton = new QPushButton(QStringLiteral("UI Web"), actions);
                uiButton->setProperty("url", uiUrl);
                connect(uiButton, &QPushButton::clicked, this,
                        [uiUrl]() { QDesktopServices::openUrl(QUrl(uiUrl)); });
                layout->addWidget(uiButton);
            }
            if (s.value(QStringLiteral("uiKind")).toString() == QLatin1String("desktop") &&
                !s.value(QStringLiteral("uiCommand")).toString().isEmpty()) {
                auto* launchButton = new QPushButton(QStringLiteral("启动桌面 UI"), actions);
                connect(launchButton, &QPushButton::clicked, this,
                        [this, i]() { launchDesktopUi(i); });
                layout->addWidget(launchButton);
            }
            layout->addStretch(1);
            actions->setLayout(layout);
            linksTable_->setCellWidget(i, 5, actions);
        }
    });
}

void AccessConsoleTab::launchDesktopUi(int row) {
    if (row < 0 || row >= links_.size()) {
        return;
    }
    const QJsonObject entry = links_.at(row).toObject();
    const QString command = entry.value(QStringLiteral("uiCommand")).toString();
    const QStringList parts = QProcess::splitCommand(command);
    if (parts.isEmpty()) {
        return;
    }
    if (QProcess::startDetached(parts.first(), parts.mid(1))) {
        setStatus(QStringLiteral("已启动 %1 的桌面 UI：%2")
                      .arg(entry.value(QStringLiteral("name")).toString(), parts.first()));
    } else {
        setStatus(QStringLiteral("无法启动桌面 UI：%1").arg(parts.first()), true);
    }
}

void AccessConsoleTab::loadProcesses() {
    requestJson(QStringLiteral("/api/state"), [this](const QJsonObject& object) {
        const QJsonArray processes = object.value(QStringLiteral("supervisor"))
                                         .toObject().value(QStringLiteral("processes")).toArray();
        processesTable_->setRowCount(processes.size());
        for (int i = 0; i < processes.size(); ++i) {
            const QJsonObject p = processes.at(i).toObject();
            const QString name = p.value(QStringLiteral("name")).toString();
            const QString state = p.value(QStringLiteral("state")).toString();
            const QString health = p.value(QStringLiteral("health")).toString();
            setCell(processesTable_, i, 0, name);
            setCell(processesTable_, i, 1,
                    QStringLiteral("%1 / %2").arg(state, health));
            setCell(processesTable_, i, 2, QString::number(
                p.value(QStringLiteral("pid")).toVariant().toLongLong()));
            setCell(processesTable_, i, 3, QString::number(p.value(QStringLiteral("restarts")).toInt()));
            setCell(processesTable_, i, 4,
                    p.value(QStringLiteral("shutdownCapable")).toBool()
                        ? (p.value(QStringLiteral("controlChannel")).toBool()
                               ? QStringLiteral("已连接") : QStringLiteral("已启用"))
                        : QStringLiteral("不支持"));

            auto* actions = new QWidget(processesTable_);
            auto* layout = new QHBoxLayout(actions);
            layout->setContentsMargins(4, 2, 4, 2);
            layout->setSpacing(5);
            const struct { const char* action; const char* label; } specs[] = {
                {"start", "启动"}, {"shutdown", "退出(指令)"},
                {"restart", "重启"}, {"kill", "强杀"}};
            for (const auto& spec : specs) {
                auto* button = new QPushButton(QString::fromLatin1(spec.label), actions);
                button->setProperty("action", QString::fromLatin1(spec.action));
                button->setProperty("process", name);
                layout->addWidget(button);
            }
            layout->addStretch(1);
            actions->setLayout(layout);
            processesTable_->setCellWidget(i, 5, actions);
        }
    });
}
