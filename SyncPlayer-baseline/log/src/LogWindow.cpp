#include "syncplayer/log/LogWindow.h"

#include <QCloseEvent>
#include <QComboBox>
#include <QDate>
#include <QDateTime>
#include <QDateTimeEdit>
#include <QFile>
#include <QFileDialog>
#include <QFont>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollBar>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QVBoxLayout>

namespace syncplayer::log {
namespace {

QString timeText(qint64 timestampMs)
{
    return QDateTime::fromMSecsSinceEpoch(timestampMs)
        .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
}

QColor levelColor(Level level)
{
    switch (level) {
    case Level::Debug:
        return QColor(130, 145, 165);
    case Level::Info:
        return QColor(64, 156, 255);
    case Level::Warn:
        return QColor(230, 160, 40);
    case Level::Error:
        return QColor(224, 86, 76);
    }
    return QColor(200, 200, 200);
}

} // namespace

LogWindow::LogWindow(QWidget* parent)
    : QDialog(parent)
{
    setObjectName(QStringLiteral("LogWindow"));
    setWindowTitle(QStringLiteral("日志中心"));
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    resize(1020, 640);
    buildUi();

    connect(&Manager::instance(), &Manager::recordAdded, this, &LogWindow::appendRow);
}

LogWindow* LogWindow::open(QWidget* parent)
{
    auto* window = new LogWindow(parent);
    window->setAttribute(Qt::WA_DeleteOnClose, true);
    window->show();
    window->raise();
    window->activateWindow();
    return window;
}

void LogWindow::buildUi()
{
    auto* filterBar = new QHBoxLayout();
    filterBar->setSpacing(8);

    levelBox_ = new QComboBox(this);
    levelBox_->setObjectName(QStringLiteral("LogFilter"));
    levelBox_->addItem(QStringLiteral("调试及以上"), static_cast<int>(Level::Debug));
    levelBox_->addItem(QStringLiteral("信息及以上"), static_cast<int>(Level::Info));
    levelBox_->addItem(QStringLiteral("警告及以上"), static_cast<int>(Level::Warn));
    levelBox_->addItem(QStringLiteral("仅错误"), static_cast<int>(Level::Error));
    levelBox_->setCurrentIndex(1);

    moduleBox_ = new QComboBox(this);
    moduleBox_->setObjectName(QStringLiteral("LogFilter"));
    moduleBox_->addItem(QStringLiteral("全部模块"), QString());
    moduleBox_->setMinimumWidth(130);

    rangeBox_ = new QComboBox(this);
    rangeBox_->setObjectName(QStringLiteral("LogFilter"));
    rangeBox_->addItem(QStringLiteral("全部时间"), 0);
    rangeBox_->addItem(QStringLiteral("最近 5 分钟"), 5);
    rangeBox_->addItem(QStringLiteral("最近 30 分钟"), 30);
    rangeBox_->addItem(QStringLiteral("最近 1 小时"), 60);
    rangeBox_->addItem(QStringLiteral("今天"), -1);
    rangeBox_->addItem(QStringLiteral("自定义"), -2);

    sinceEdit_ = new QDateTimeEdit(QDateTime::currentDateTime().addSecs(-3600), this);
    sinceEdit_->setDisplayFormat(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    sinceEdit_->setCalendarPopup(true);
    untilEdit_ = new QDateTimeEdit(QDateTime::currentDateTime(), this);
    untilEdit_->setDisplayFormat(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    untilEdit_->setCalendarPopup(true);
    sinceEdit_->setEnabled(false);
    untilEdit_->setEnabled(false);

    searchEdit_ = new QLineEdit(this);
    searchEdit_->setPlaceholderText(QStringLiteral("关键字 / 模块过滤"));

    refreshButton_ = new QPushButton(QStringLiteral("刷新"), this);
    exportButton_ = new QPushButton(QStringLiteral("导出"), this);
    clearButton_ = new QPushButton(QStringLiteral("清空"), this);

    filterBar->addWidget(levelBox_);
    filterBar->addWidget(moduleBox_);
    filterBar->addWidget(rangeBox_);
    filterBar->addWidget(sinceEdit_);
    filterBar->addWidget(untilEdit_);
    filterBar->addWidget(searchEdit_, 1);
    filterBar->addWidget(refreshButton_);
    filterBar->addWidget(exportButton_);
    filterBar->addWidget(clearButton_);

    table_ = new QTableWidget(this);
    table_->setObjectName(QStringLiteral("LogTable"));
    table_->setColumnCount(4);
    table_->setHorizontalHeaderLabels({QStringLiteral("时间"), QStringLiteral("级别"),
                                       QStringLiteral("模块"), QStringLiteral("内容")});
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    table_->verticalHeader()->setVisible(false);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setAlternatingRowColors(true);
    QFont mono(QStringLiteral("Consolas"));
    mono.setStyleHint(QFont::Monospace);
    table_->setFont(mono);

    summaryLabel_ = new QLabel(this);
    summaryLabel_->setObjectName(QStringLiteral("HintLabel"));

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->setSpacing(8);
    layout->addLayout(filterBar);
    layout->addWidget(table_, 1);
    layout->addWidget(summaryLabel_);

    connect(rangeBox_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) {
                updateTimeEditors();
                reload();
            });
    connect(levelBox_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { reload(); });
    connect(moduleBox_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { reload(); });
    connect(sinceEdit_, &QDateTimeEdit::dateTimeChanged, this,
            [this](const QDateTime&) { reload(); });
    connect(untilEdit_, &QDateTimeEdit::dateTimeChanged, this,
            [this](const QDateTime&) { reload(); });
    connect(searchEdit_, &QLineEdit::textChanged, this, [this](const QString&) { reload(); });
    connect(refreshButton_, &QPushButton::clicked, this, &LogWindow::reload);
    connect(exportButton_, &QPushButton::clicked, this, &LogWindow::exportRecords);
    connect(clearButton_, &QPushButton::clicked, this, [this] {
        Manager::instance().clearMemory();
        reload();
    });

    updateTimeEditors();
}

void LogWindow::showEvent(QShowEvent* event)
{
    QDialog::showEvent(event);
    refreshModules();
    reload();
}

void LogWindow::closeEvent(QCloseEvent* event)
{
    QDialog::closeEvent(event);
}

void LogWindow::updateTimeEditors()
{
    const int range = rangeBox_->currentData().toInt();
    const bool custom = range == -2;
    sinceEdit_->setEnabled(custom);
    untilEdit_->setEnabled(custom);
}

Filter LogWindow::currentFilter() const
{
    Filter filter;
    filter.minLevel = static_cast<Level>(levelBox_->currentData().toInt());
    filter.module = moduleBox_->currentData().toString();
    filter.text = searchEdit_->text().trimmed();

    const int range = rangeBox_->currentData().toInt();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (range > 0) {
        filter.sinceMs = now - static_cast<qint64>(range) * 60 * 1000;
    } else if (range == -1) {
        filter.sinceMs = QDateTime(QDate::currentDate(), QTime(0, 0)).toMSecsSinceEpoch();
    } else if (range == -2) {
        filter.sinceMs = sinceEdit_->dateTime().toMSecsSinceEpoch();
        filter.untilMs = untilEdit_->dateTime().toMSecsSinceEpoch();
    }
    return filter;
}

bool LogWindow::matchesCurrentFilter(const Record& record) const
{
    return currentFilter().matches(record);
}

void LogWindow::refreshModules()
{
    const QString selected = moduleBox_->currentData().toString();
    const QStringList modules = Manager::instance().modules();
    QSignalBlocker blocker(moduleBox_);
    moduleBox_->clear();
    moduleBox_->addItem(QStringLiteral("全部模块"), QString());
    for (const QString& module : modules) {
        moduleBox_->addItem(module, module);
    }
    const int index = moduleBox_->findData(selected);
    moduleBox_->setCurrentIndex(index >= 0 ? index : 0);
}

void LogWindow::reload()
{
    const Filter filter = currentFilter();
    const QVector<Record> records = Manager::instance().query(filter);

    table_->setUpdatesEnabled(false);
    table_->setRowCount(0);
    table_->setRowCount(records.size());
    for (int row = 0; row < records.size(); ++row) {
        const Record& record = records[static_cast<int>(row)];
        auto* timeItem = new QTableWidgetItem(timeText(record.timestampMs));
        auto* levelItem = new QTableWidgetItem(levelName(record.level));
        levelItem->setForeground(levelColor(record.level));
        auto* moduleItem = new QTableWidgetItem(record.module);
        auto* messageItem = new QTableWidgetItem(record.message);
        messageItem->setToolTip(
            record.file.isEmpty()
                ? record.message
                : QStringLiteral("%1\n%2:%3").arg(record.message, record.file)
                      .arg(record.line));
        table_->setItem(row, 0, timeItem);
        table_->setItem(row, 1, levelItem);
        table_->setItem(row, 2, moduleItem);
        table_->setItem(row, 3, messageItem);
    }
    table_->setUpdatesEnabled(true);

    summaryLabel_->setText(
        QStringLiteral("显示 %1 条 / 内存 %2 条    日志文件：%3")
            .arg(records.size())
            .arg(Manager::instance().records().size())
            .arg(Manager::instance().currentFile().isEmpty()
                     ? QStringLiteral("（未启动）")
                     : Manager::instance().currentFile()));

    if (!records.isEmpty()) {
        table_->scrollToBottom();
    }
}

void LogWindow::appendRow(const Record& record)
{
    if (!isVisible() || !matchesCurrentFilter(record)) {
        return;
    }
    QScrollBar* bar = table_->verticalScrollBar();
    const bool atBottom = bar == nullptr || bar->value() >= bar->maximum() - 4;
    const int row = table_->rowCount();
    table_->insertRow(row);
    auto* levelItem = new QTableWidgetItem(levelName(record.level));
    levelItem->setForeground(levelColor(record.level));
    table_->setItem(row, 0, new QTableWidgetItem(timeText(record.timestampMs)));
    table_->setItem(row, 1, levelItem);
    table_->setItem(row, 2, new QTableWidgetItem(record.module));
    table_->setItem(row, 3, new QTableWidgetItem(record.message));
    if (atBottom) {
        table_->scrollToBottom();
    }
    summaryLabel_->setText(
        QStringLiteral("显示 %1 条 / 内存 %2 条    日志文件：%3")
            .arg(table_->rowCount())
            .arg(Manager::instance().records().size())
            .arg(Manager::instance().currentFile()));
}

void LogWindow::exportRecords()
{
    const QVector<Record> records = Manager::instance().query(currentFilter());
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出日志"), QStringLiteral("syncplayer-log.csv"),
        QStringLiteral("CSV 文件 (*.csv);;文本文件 (*.txt)"));
    if (path.isEmpty()) {
        return;
    }
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        QMessageBox::warning(this, QStringLiteral("导出失败"),
                             QStringLiteral("无法写入文件：%1").arg(path));
        return;
    }
    if (path.endsWith(QStringLiteral(".txt"), Qt::CaseInsensitive)) {
        for (const Record& record : records) {
            const QString line = QStringLiteral("%1 [%2] [%3] %4\n")
                                     .arg(timeText(record.timestampMs), levelName(record.level),
                                          record.module, record.message);
            file.write(line.toUtf8());
        }
    } else {
        file.write("\xEF\xBB\xBF");
        file.write(QStringLiteral("时间,级别,模块,内容\n").toUtf8());
        for (const Record& record : records) {
            QString message = record.message;
            message.replace(QLatin1Char('"'), QStringLiteral("\"\""));
            const QString line = QStringLiteral("\"%1\",\"%2\",\"%3\",\"%4\"\n")
                                     .arg(timeText(record.timestampMs), levelName(record.level),
                                          record.module, message);
            file.write(line.toUtf8());
        }
    }
    file.close();
    Manager::instance().write(Level::Info, QStringLiteral("Log"),
                              QStringLiteral("日志已导出：%1（%2 条）").arg(path).arg(records.size()));
}

} // namespace syncplayer::log
