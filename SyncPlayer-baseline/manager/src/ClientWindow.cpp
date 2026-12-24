#include "ClientWindow.h"

#include <QDateTime>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QAbstractItemView>

#include "ClientService.h"
#include "ProcessControl.h"

namespace syncplayer::manager {

ClientWindow::ClientWindow(ClientService& service, QWidget* parent)
    : QMainWindow(parent)
    , service_(service)
{
    setWindowTitle(QStringLiteral("SyncPlayer 设备端"));
    resize(760, 560);

    auto* central = new QWidget();
    auto* layout = new QVBoxLayout(central);
    infoLabel_ = new QLabel(QStringLiteral("管理端: %1:%2")
                                .arg(service_.config().managerHost)
                                .arg(service_.config().managerPort));
    layout->addWidget(infoLabel_);

    auto* buttons = new QHBoxLayout();
    auto* startButton = new QPushButton(QStringLiteral("启动"));
    auto* stopButton = new QPushButton(QStringLiteral("停止"));
    auto* restartButton = new QPushButton(QStringLiteral("重启"));
    buttons->addWidget(startButton);
    buttons->addWidget(stopButton);
    buttons->addWidget(restartButton);
    buttons->addStretch(1);
    layout->addLayout(buttons);

    appTable_ = new QTableWidget();
    appTable_->setColumnCount(5);
    appTable_->setHorizontalHeaderLabels({QStringLiteral("程序"), QStringLiteral("GUID"),
                                          QStringLiteral("状态"), QStringLiteral("PID"),
                                          QStringLiteral("版本")});
    appTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    appTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    appTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    appTable_->horizontalHeader()->setStretchLastSection(true);
    appTable_->verticalHeader()->setVisible(false);
    layout->addWidget(appTable_, 1);

    logView_ = new QPlainTextEdit();
    logView_->setReadOnly(true);
    layout->addWidget(logView_, 1);
    setCentralWidget(central);

    connect(startButton, &QPushButton::clicked, this, [this] {
        QString error;
        if (!service_.startApp(selectedAppId(), &error)) {
            appendLog(QStringLiteral("启动失败: %1").arg(error));
        }
    });
    connect(stopButton, &QPushButton::clicked, this, [this] {
        QString error;
        if (!service_.stopApp(selectedAppId(), &error)) {
            appendLog(QStringLiteral("停止失败: %1").arg(error));
        }
    });
    connect(restartButton, &QPushButton::clicked, this, [this] {
        QString error;
        if (!service_.restartApp(selectedAppId(), &error)) {
            appendLog(QStringLiteral("重启失败: %1").arg(error));
        }
    });
    connect(&service_, &ClientService::logMessage, this, &ClientWindow::appendLog);

    timer_ = new QTimer(this);
    timer_->setInterval(1000);
    connect(timer_, &QTimer::timeout, this, &ClientWindow::refresh);
    timer_->start();
    refresh();
}

void ClientWindow::refresh()
{
    const QList<ManagedAppConfig>& apps = service_.apps();
    appTable_->setRowCount(apps.size());
    int row = 0;
    for (const ManagedAppConfig& app : apps) {
        const ProcessStatus status = service_.appStatus(app);
        auto* nameItem = new QTableWidgetItem(app.name);
        nameItem->setData(Qt::UserRole, app.id);
        appTable_->setItem(row, 0, nameItem);
        appTable_->setItem(row, 1, new QTableWidgetItem(app.guid));
        appTable_->setItem(row, 2, new QTableWidgetItem(status.running
                                                            ? QStringLiteral("运行中")
                                                            : QStringLiteral("已停止")));
        appTable_->setItem(row, 3,
                           new QTableWidgetItem(QString::number(status.pid)));
        appTable_->setItem(row, 4,
                           new QTableWidgetItem(ProcessControl::fileVersion(app.path)));
        ++row;
    }
    if (appTable_->currentRow() < 0 && appTable_->rowCount() > 0) {
        appTable_->selectRow(0);
    }
}

QString ClientWindow::selectedAppId() const
{
    const int row = appTable_->currentRow();
    if (row < 0 || appTable_->item(row, 0) == nullptr) {
        return {};
    }
    return appTable_->item(row, 0)->data(Qt::UserRole).toString();
}

void ClientWindow::appendLog(const QString& text)
{
    logView_->appendPlainText(QStringLiteral("[%1] %2")
                                  .arg(QDateTime::currentDateTime().toString(
                                           QStringLiteral("HH:mm:ss")))
                                  .arg(text));
}

} // namespace syncplayer::manager
