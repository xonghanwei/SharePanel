#include "ManagerWindow.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QCryptographicHash>
#include <QAbstractItemView>

#include "ManagerService.h"

namespace syncplayer::manager {

namespace {

QString formatBytes(qint64 bytes)
{
    if (bytes >= 1024LL * 1024 * 1024) {
        return QStringLiteral("%1 GB").arg(bytes / (1024.0 * 1024 * 1024), 0, 'f', 2);
    }
    if (bytes >= 1024 * 1024) {
        return QStringLiteral("%1 MB").arg(bytes / (1024.0 * 1024), 0, 'f', 2);
    }
    if (bytes >= 1024) {
        return QStringLiteral("%1 KB").arg(bytes / 1024.0, 0, 'f', 1);
    }
    return QStringLiteral("%1 B").arg(bytes);
}

QString hashFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(&file);
    return QString::fromLatin1(hash.result().toHex());
}

QTableWidget* makeTable(const QStringList& headers)
{
    auto* table = new QTableWidget();
    table->setColumnCount(headers.size());
    table->setHorizontalHeaderLabels(headers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->horizontalHeader()->setStretchLastSection(true);
    table->verticalHeader()->setVisible(false);
    return table;
}

} // namespace

ManagerWindow::ManagerWindow(ManagerService& service, QWidget* parent)
    : QMainWindow(parent)
    , service_(service)
{
    buildUi();
    connect(&service_, &ManagerService::logMessage, this, &ManagerWindow::appendLog);
    timer_ = new QTimer(this);
    timer_->setInterval(2000);
    connect(timer_, &QTimer::timeout, this, [this] {
        refreshClients();
        refreshTasks();
    });
    timer_->start();
    refreshClients();
    refreshShared();
    refreshTasks();
}

void ManagerWindow::buildUi()
{
    setWindowTitle(QStringLiteral("SyncPlayer 远程管理工具"));
    resize(1180, 720);

    auto* tabs = new QTabWidget();

    // ---- 客户端 ----
    auto* clientPage = new QWidget();
    auto* clientLayout = new QVBoxLayout(clientPage);
    auto* buttonRow = new QHBoxLayout();
    auto addButton = [&](const QString& text) {
        auto* button = new QPushButton(text);
        buttonRow->addWidget(button);
        return button;
    };
    auto* startButton = addButton(QStringLiteral("启动"));
    auto* stopButton = addButton(QStringLiteral("停止"));
    auto* restartButton = addButton(QStringLiteral("重启"));
    auto* downloadButton = addButton(QStringLiteral("从客户端下载"));
    auto* uploadButton = addButton(QStringLiteral("上传到客户端"));
    auto* upgradeButton = addButton(QStringLiteral("升级程序"));
    auto* rollbackButton = addButton(QStringLiteral("回滚"));
    buttonRow->addStretch(1);
    clientLayout->addLayout(buttonRow);

    clientTable_ = makeTable({QStringLiteral("设备"), QStringLiteral("主机"),
                              QStringLiteral("平台"), QStringLiteral("程序"),
                              QStringLiteral("运行"), QStringLiteral("PID"),
                              QStringLiteral("版本"), QStringLiteral("在线"),
                              QStringLiteral("最后心跳"), QStringLiteral("GUID")});
    clientLayout->addWidget(clientTable_, 1);
    statusLabel_ = new QLabel(QStringLiteral("就绪"));
    clientLayout->addWidget(statusLabel_);
    tabs->addTab(clientPage, QStringLiteral("客户端"));

    connect(startButton, &QPushButton::clicked, this, &ManagerWindow::onStart);
    connect(stopButton, &QPushButton::clicked, this, &ManagerWindow::onStop);
    connect(restartButton, &QPushButton::clicked, this, &ManagerWindow::onRestart);
    connect(downloadButton, &QPushButton::clicked, this, &ManagerWindow::onDownloadFromClient);
    connect(uploadButton, &QPushButton::clicked, this, &ManagerWindow::onUploadToClient);
    connect(upgradeButton, &QPushButton::clicked, this, &ManagerWindow::onUpgrade);
    connect(rollbackButton, &QPushButton::clicked, this, &ManagerWindow::onRollback);

    // ---- 共享文件 ----
    auto* sharedPage = new QWidget();
    auto* sharedLayout = new QVBoxLayout(sharedPage);
    auto* sharedButtons = new QHBoxLayout();
    auto* importButton = new QPushButton(QStringLiteral("导入文件"));
    auto* saveButton = new QPushButton(QStringLiteral("保存到本机"));
    auto* deleteButton = new QPushButton(QStringLiteral("删除"));
    sharedButtons->addWidget(importButton);
    sharedButtons->addWidget(saveButton);
    sharedButtons->addWidget(deleteButton);
    sharedButtons->addStretch(1);
    sharedLayout->addLayout(sharedButtons);
    sharedTable_ = makeTable({QStringLiteral("文件"), QStringLiteral("大小"),
                              QStringLiteral("修改时间")});
    sharedLayout->addWidget(sharedTable_, 1);
    tabs->addTab(sharedPage, QStringLiteral("共享文件"));
    connect(importButton, &QPushButton::clicked, this, &ManagerWindow::onImportShared);
    connect(saveButton, &QPushButton::clicked, this, &ManagerWindow::onSaveShared);
    connect(deleteButton, &QPushButton::clicked, this, &ManagerWindow::onDeleteShared);

    // ---- 任务 ----
    auto* taskPage = new QWidget();
    auto* taskLayout = new QVBoxLayout(taskPage);
    taskTable_ = makeTable({QStringLiteral("设备"), QStringLiteral("程序"),
                            QStringLiteral("类型"), QStringLiteral("状态"),
                            QStringLiteral("详情")});
    taskLayout->addWidget(taskTable_, 1);
    tabs->addTab(taskPage, QStringLiteral("任务"));

    // ---- 日志 ----
    logView_ = new QPlainTextEdit();
    logView_->setReadOnly(true);
    tabs->addTab(logView_, QStringLiteral("日志"));

    setCentralWidget(tabs);
}

void ManagerWindow::refreshClients()
{
    const QJsonObject snapshot = service_.clientSnapshot();
    const QJsonArray clients = snapshot.value(QStringLiteral("clients")).toArray();
    int rows = 0;
    for (const QJsonValue& value : clients) {
        const QJsonObject client = value.toObject();
        const QJsonArray apps = client.value(QStringLiteral("apps")).toArray();
        rows += qMax(1, apps.size());
    }
    clientTable_->setRowCount(rows);
    int row = 0;
    for (const QJsonValue& value : clients) {
        const QJsonObject client = value.toObject();
        const QString deviceId = client.value(QStringLiteral("deviceId")).toString();
        const QJsonArray apps = client.value(QStringLiteral("apps")).toArray();
        const qint64 lastSeen = static_cast<qint64>(
            client.value(QStringLiteral("lastSeenMs")).toDouble());
        const QString lastSeenText = lastSeen > 0
            ? QDateTime::fromMSecsSinceEpoch(lastSeen).toString(QStringLiteral("HH:mm:ss"))
            : QStringLiteral("-");
        if (apps.isEmpty()) {
            auto setCell = [&](int column, const QString& text) {
                clientTable_->setItem(row, column, new QTableWidgetItem(text));
            };
            setCell(0, QStringLiteral("%1 (%2)").arg(deviceId).arg(client.value(QStringLiteral("hostname")).toString()));
            setCell(1, client.value(QStringLiteral("hostname")).toString());
            setCell(2, client.value(QStringLiteral("platform")).toString());
            setCell(3, QStringLiteral("-"));
            setCell(4, QStringLiteral("-"));
            setCell(5, QStringLiteral("-"));
            setCell(6, QStringLiteral("-"));
            setCell(7, client.value(QStringLiteral("online")).toBool() ? QStringLiteral("在线")
                                                                      : QStringLiteral("离线"));
            setCell(8, lastSeenText);
            setCell(9, QStringLiteral("-"));
            clientTable_->item(row, 0)->setData(Qt::UserRole, deviceId);
            ++row;
            continue;
        }
        for (const QJsonValue& appValue : apps) {
            const QJsonObject app = appValue.toObject();
            auto setCell = [&](int column, const QString& text) {
                clientTable_->setItem(row, column, new QTableWidgetItem(text));
            };
            setCell(0, deviceId);
            setCell(1, client.value(QStringLiteral("hostname")).toString());
            setCell(2, client.value(QStringLiteral("platform")).toString());
            setCell(3, app.value(QStringLiteral("name")).toString());
            const bool running = app.value(QStringLiteral("running")).toBool();
            setCell(4, running ? QStringLiteral("运行中") : QStringLiteral("已停止"));
            setCell(5, QString::number(
                           static_cast<qint64>(app.value(QStringLiteral("pid")).toDouble())));
            setCell(6, app.value(QStringLiteral("version")).toString());
            setCell(7, client.value(QStringLiteral("online")).toBool() ? QStringLiteral("在线")
                                                                      : QStringLiteral("离线"));
            setCell(8, lastSeenText);
            setCell(9, app.value(QStringLiteral("guid")).toString());
            clientTable_->item(row, 0)->setData(Qt::UserRole, deviceId);
            clientTable_->item(row, 3)->setData(Qt::UserRole,
                                                app.value(QStringLiteral("id")).toString());
            ++row;
        }
    }
}

void ManagerWindow::refreshShared()
{
    const QJsonObject object = service_.sharedFiles();
    const QJsonArray files = object.value(QStringLiteral("files")).toArray();
    sharedTable_->setRowCount(files.size());
    int row = 0;
    for (const QJsonValue& value : files) {
        const QJsonObject file = value.toObject();
        const QString path = file.value(QStringLiteral("path")).toString();
        auto* pathItem = new QTableWidgetItem(path);
        pathItem->setData(Qt::UserRole, path);
        sharedTable_->setItem(row, 0, pathItem);
        const qint64 size =
            static_cast<qint64>(file.value(QStringLiteral("sizeBytes")).toDouble());
        sharedTable_->setItem(row, 1, new QTableWidgetItem(formatBytes(size)));
        sharedTable_->setItem(
            row, 2,
            new QTableWidgetItem(QDateTime::fromMSecsSinceEpoch(
                                     static_cast<qint64>(file.value(QStringLiteral("modifiedMs"))
                                                             .toDouble()))
                                     .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))));
        ++row;
    }
}

void ManagerWindow::refreshTasks()
{
    const QJsonArray clients =
        service_.clientSnapshot().value(QStringLiteral("clients")).toArray();
    int rows = 0;
    for (const QJsonValue& value : clients) {
        rows += value.toObject().value(QStringLiteral("commands")).toArray().size();
    }
    taskTable_->setRowCount(rows);
    int row = 0;
    for (const QJsonValue& value : clients) {
        const QJsonObject client = value.toObject();
        const QString deviceId = client.value(QStringLiteral("deviceId")).toString();
        for (const QJsonValue& commandValue :
             client.value(QStringLiteral("commands")).toArray()) {
            const QJsonObject command = commandValue.toObject();
            const bool done = command.value(QStringLiteral("done")).toBool();
            const bool ok = command.value(QStringLiteral("ok")).toBool();
            const QString status = !done ? QStringLiteral("待执行")
                                         : (ok ? QStringLiteral("成功") : QStringLiteral("失败"));
            const QString type = command.value(QStringLiteral("type")).toString();
            const QJsonObject payload = command.value(QStringLiteral("payload")).toObject();
            const QString appId = payload.value(QStringLiteral("appId")).toString();
            taskTable_->setItem(row, 0, new QTableWidgetItem(deviceId));
            taskTable_->setItem(row, 1, new QTableWidgetItem(appId));
            taskTable_->setItem(row, 2, new QTableWidgetItem(type));
            taskTable_->setItem(row, 3, new QTableWidgetItem(status));
            taskTable_->setItem(
                row, 4, new QTableWidgetItem(command.value(QStringLiteral("detail")).toString()));
            ++row;
        }
    }
}

void ManagerWindow::appendLog(const QString& text)
{
    logView_->appendPlainText(QStringLiteral("[%1] %2")
                                  .arg(QDateTime::currentDateTime().toString(
                                           QStringLiteral("HH:mm:ss")))
                                  .arg(text));
}

QString ManagerWindow::selectedDeviceId() const
{
    const int row = clientTable_->currentRow();
    if (row < 0 || clientTable_->item(row, 0) == nullptr) {
        return {};
    }
    return clientTable_->item(row, 0)->data(Qt::UserRole).toString();
}

QString ManagerWindow::selectedAppId() const
{
    const int row = clientTable_->currentRow();
    if (row < 0 || clientTable_->item(row, 3) == nullptr) {
        return {};
    }
    return clientTable_->item(row, 3)->data(Qt::UserRole).toString();
}

bool ManagerWindow::requireSelection(QString* deviceId, QString* appId)
{
    const QString device = selectedDeviceId();
    const QString app = selectedAppId();
    if (device.isEmpty() || app.isEmpty()) {
        statusLabel_->setText(QStringLiteral("请先在客户端表中选择设备和程序"));
        return false;
    }
    if (deviceId != nullptr) {
        *deviceId = device;
    }
    if (appId != nullptr) {
        *appId = app;
    }
    return true;
}

void ManagerWindow::sendCommand(const QString& type, const QJsonObject& payload)
{
    QString deviceId;
    QString appId;
    if (!requireSelection(&deviceId, &appId)) {
        return;
    }
    QJsonObject body = payload;
    body.insert(QStringLiteral("appId"), appId);
    QString error;
    const QString commandId = service_.enqueueCommand(deviceId, type, body, &error);
    if (commandId.isEmpty()) {
        statusLabel_->setText(QStringLiteral("命令下发失败: %1").arg(error));
        return;
    }
    statusLabel_->setText(QStringLiteral("已下发 %1: %2").arg(type, commandId.left(8)));
    appendLog(QStringLiteral("下发 %1 -> %2/%3").arg(type, deviceId, appId));
    refreshTasks();
}

void ManagerWindow::onStart()
{
    sendCommand(QStringLiteral("start"), {});
}

void ManagerWindow::onStop()
{
    sendCommand(QStringLiteral("stop"), {});
}

void ManagerWindow::onRestart()
{
    sendCommand(QStringLiteral("restart"), {});
}

void ManagerWindow::onDownloadFromClient()
{
    QString deviceId;
    if (!requireSelection(&deviceId, nullptr)) {
        return;
    }
    bool ok = false;
    const QString remotePath = QInputDialog::getText(
        this, QStringLiteral("从客户端下载"),
        QStringLiteral("客户端本地文件或目录路径："), QLineEdit::Normal, QString(), &ok);
    if (!ok || remotePath.trimmed().isEmpty()) {
        return;
    }
    QJsonObject payload;
    payload.insert(QStringLiteral("remotePath"), remotePath.trimmed());
    payload.insert(QStringLiteral("name"), QFileInfo(remotePath.trimmed()).fileName());
    sendCommand(QStringLiteral("downloadFile"), payload);
}

void ManagerWindow::onUploadToClient()
{
    QString deviceId;
    if (!requireSelection(&deviceId, nullptr)) {
        return;
    }
    const QStringList modes{QStringLiteral("文件"), QStringLiteral("文件夹")};
    bool ok = false;
    const QString mode = QInputDialog::getItem(
        this, QStringLiteral("上传到客户端"), QStringLiteral("类型："), modes, 0, false, &ok);
    if (!ok) {
        return;
    }
    QList<QPair<QString, QString>> jobs;  // 本地文件 -> 客户端目标路径
    QString targetDir;
    if (mode == QStringLiteral("文件")) {
        const QStringList sources =
            QFileDialog::getOpenFileNames(this, QStringLiteral("选择要上传的文件"));
        if (sources.isEmpty()) {
            return;
        }
        targetDir = QInputDialog::getText(
            this, QStringLiteral("上传到客户端"), QStringLiteral("客户端目标目录："),
            QLineEdit::Normal, QString(), &ok);
        if (!ok || targetDir.trimmed().isEmpty()) {
            return;
        }
        for (const QString& source : sources) {
            jobs.append(qMakePair(
                source, QDir(targetDir.trimmed()).filePath(QFileInfo(source).fileName())));
        }
    } else {
        const QString folder =
            QFileDialog::getExistingDirectory(this, QStringLiteral("选择要上传的文件夹"));
        if (folder.isEmpty()) {
            return;
        }
        targetDir = QInputDialog::getText(
            this, QStringLiteral("上传到客户端"), QStringLiteral("客户端目标目录："),
            QLineEdit::Normal, QString(), &ok);
        if (!ok || targetDir.trimmed().isEmpty()) {
            return;
        }
        QDirIterator it(folder, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            const QString relative = QDir(folder).relativeFilePath(it.filePath());
            jobs.append(qMakePair(it.filePath(),
                                  QDir(targetDir.trimmed()).filePath(relative)));
        }
    }
    for (const auto& job : jobs) {
        QString error;
        const QString relative = service_.importSharedFile(job.first, &error);
        if (relative.isEmpty()) {
            appendLog(QStringLiteral("导入共享库失败: %1").arg(error));
            continue;
        }
        QJsonObject payload;
        payload.insert(QStringLiteral("source"), relative);
        payload.insert(QStringLiteral("targetPath"), job.second);
        sendCommand(QStringLiteral("uploadFile"), payload);
    }
}

void ManagerWindow::onUpgrade()
{
    QString deviceId;
    QString appId;
    if (!requireSelection(&deviceId, &appId)) {
        return;
    }
    const QString source =
        QFileDialog::getOpenFileName(this, QStringLiteral("选择升级包（将替换目标程序）"));
    if (source.isEmpty()) {
        return;
    }
    QString error;
    const QString relative = service_.importSharedFile(source, &error);
    if (relative.isEmpty()) {
        statusLabel_->setText(QStringLiteral("导入升级包失败: %1").arg(error));
        return;
    }
    const QString absolute = QDir(service_.sharedRoot()).filePath(relative);
    QJsonObject payload;
    payload.insert(QStringLiteral("source"), relative);
    payload.insert(QStringLiteral("sha256"), hashFile(absolute));
    payload.insert(QStringLiteral("restart"), true);
    sendCommand(QStringLiteral("upgrade"), payload);
}

void ManagerWindow::onRollback()
{
    sendCommand(QStringLiteral("rollback"), {});
}

void ManagerWindow::onImportShared()
{
    const QStringList files = QFileDialog::getOpenFileNames(this, QStringLiteral("导入到共享库"));
    for (const QString& file : files) {
        QString error;
        if (service_.importSharedFile(file, &error).isEmpty()) {
            appendLog(QStringLiteral("导入失败 %1: %2").arg(file, error));
        }
    }
    refreshShared();
}

void ManagerWindow::onDeleteShared()
{
    const int row = sharedTable_->currentRow();
    if (row < 0 || sharedTable_->item(row, 0) == nullptr) {
        return;
    }
    const QString relative = sharedTable_->item(row, 0)->data(Qt::UserRole).toString();
    if (QMessageBox::question(this, QStringLiteral("删除"),
                              QStringLiteral("从共享库删除 %1？").arg(relative)) !=
        QMessageBox::Yes) {
        return;
    }
    QFile::remove(QDir(service_.sharedRoot()).filePath(relative));
    refreshShared();
}

void ManagerWindow::onSaveShared()
{
    const int row = sharedTable_->currentRow();
    if (row < 0 || sharedTable_->item(row, 0) == nullptr) {
        return;
    }
    const QString relative = sharedTable_->item(row, 0)->data(Qt::UserRole).toString();
    const QString target = QFileDialog::getSaveFileName(
        this, QStringLiteral("保存到本机"), QFileInfo(relative).fileName());
    if (target.isEmpty()) {
        return;
    }
    QFile::remove(target);
    if (!QFile::copy(QDir(service_.sharedRoot()).filePath(relative), target)) {
        statusLabel_->setText(QStringLiteral("保存失败"));
    }
}

} // namespace syncplayer::manager
