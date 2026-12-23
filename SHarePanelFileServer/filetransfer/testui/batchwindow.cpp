#include "batchwindow.h"

#include "clioptions.h"
#include "transferserver.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSpinBox>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

namespace {

QStringList readTextLines(const QString &path)
{
    QStringList lines;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return lines;
    const QByteArray data = file.read(4 * 1024 * 1024);
    file.close();
    const QStringList raw = QString::fromUtf8(data).split(QRegularExpression(QStringLiteral("[\r\n]")),
                                                          Qt::SkipEmptyParts);
    for (const QString &line : raw) {
        const QString trimmed = line.trimmed();
        if (!trimmed.isEmpty())
            lines << trimmed;
    }
    return lines;
}

} // namespace

DropFrame::DropFrame(QWidget *parent)
    : QFrame(parent)
{
    setAcceptDrops(true);
    setFrameShape(QFrame::StyledPanel);
    setMinimumHeight(64);
    QVBoxLayout *layout = new QVBoxLayout(this);
    m_hint = new QLabel(this);
    m_hint->setAlignment(Qt::AlignCenter);
    m_hint->setWordWrap(true);
    layout->addWidget(m_hint);
    setHint(QStringLiteral("拖拽文件到此处，或点击“选择文件”"));
}

void DropFrame::setHint(const QString &text)
{
    if (m_hint)
        m_hint->setText(text);
}

void DropFrame::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData()->hasUrls() || event->mimeData()->hasText())
        event->acceptProposedAction();
    else
        event->ignore();
}

void DropFrame::dragMoveEvent(QDragMoveEvent *event)
{
    if (event->mimeData()->hasUrls() || event->mimeData()->hasText())
        event->acceptProposedAction();
    else
        event->ignore();
}

void DropFrame::dropEvent(QDropEvent *event)
{
    QStringList paths;
    QString text;
    const QMimeData *mime = event->mimeData();
    if (mime->hasUrls()) {
        const QList<QUrl> urls = mime->urls();
        for (const QUrl &url : urls) {
            if (url.isLocalFile())
                paths << url.toLocalFile();
        }
    }
    if (mime->hasText())
        text = mime->text();
    event->acceptProposedAction();
    emit dropped(paths, text);
}

BatchWindow::BatchWindow(QWidget *parent)
    : QWidget(parent), m_manager(new BatchTransferManager(this))
{
    setWindowTitle(QStringLiteral("多文件批量传输测试 UI"));
    buildUi();

    connect(m_manager, &BatchTransferManager::taskAdded, this, &BatchWindow::onTaskAdded);
    connect(m_manager, &BatchTransferManager::taskUpdated, this, &BatchWindow::onTaskUpdated);
    connect(m_manager, &BatchTransferManager::taskProgress, this, &BatchWindow::onTaskProgress);
    connect(m_manager, &BatchTransferManager::taskFinished, this, &BatchWindow::onTaskFinished);
    connect(m_manager, &BatchTransferManager::batchFinished, this, &BatchWindow::onBatchFinished);
    connect(m_manager, &BatchTransferManager::logLine, this, &BatchWindow::onLogLine);

    m_speedTimer = new QTimer(this);
    m_speedTimer->setInterval(1000);
    connect(m_speedTimer, &QTimer::timeout, this, &BatchWindow::refreshSpeeds);
    m_speedTimer->start();

    applyModeUi();
    refreshButtons();
    refreshStats();
    appendLog(QStringLiteral("就绪：选择“推送 send”或“拉取 pull”，可先启动本地接收端自测。"));
}

BatchWindow::~BatchWindow()
{
    if (m_server)
        stopServer();
}

void BatchWindow::buildUi()
{
    QVBoxLayout *root = new QVBoxLayout(this);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(8);

    // 1) 连接设置
    QGroupBox *connGroup = new QGroupBox(QStringLiteral("连接设置"), this);
    QHBoxLayout *connLayout = new QHBoxLayout(connGroup);
    m_mode = new QComboBox(connGroup);
    m_mode->addItem(QStringLiteral("推送 send"), QStringLiteral("send"));
    m_mode->addItem(QStringLiteral("拉取 pull"), QStringLiteral("pull"));
    m_host = new QLineEdit(QStringLiteral("127.0.0.1"), connGroup);
    m_host->setMinimumWidth(140);
    m_port = new QSpinBox(connGroup);
    m_port->setRange(1, 65535);
    m_port->setValue(9600);
    m_concurrent = new QSpinBox(connGroup);
    m_concurrent->setRange(1, 4);
    m_concurrent->setValue(2);
    m_timeout = new QSpinBox(connGroup);
    m_timeout->setRange(1, 600);
    m_timeout->setValue(30);
    m_overwrite = new QCheckBox(QStringLiteral("覆盖"), connGroup);
    m_resume = new QCheckBox(QStringLiteral("续传"), connGroup);
    m_resume->setChecked(true);

    connLayout->addWidget(new QLabel(QStringLiteral("模式："), connGroup));
    connLayout->addWidget(m_mode);
    connLayout->addWidget(new QLabel(QStringLiteral("目标主机："), connGroup));
    connLayout->addWidget(m_host, 1);
    connLayout->addWidget(new QLabel(QStringLiteral("端口："), connGroup));
    connLayout->addWidget(m_port);
    connLayout->addWidget(new QLabel(QStringLiteral("并发："), connGroup));
    connLayout->addWidget(m_concurrent);
    connLayout->addWidget(new QLabel(QStringLiteral("超时(秒)："), connGroup));
    connLayout->addWidget(m_timeout);
    connLayout->addWidget(m_overwrite);
    connLayout->addWidget(m_resume);
    root->addWidget(connGroup);

    // 2) 本地接收端
    QGroupBox *serverGroup = new QGroupBox(QStringLiteral("本地接收端（自测用）"), this);
    QHBoxLayout *serverLayout = new QHBoxLayout(serverGroup);
    m_listenPort = new QSpinBox(serverGroup);
    m_listenPort->setRange(1, 65535);
    m_listenPort->setValue(9701);
    m_storeDir = new QLineEdit(serverGroup);
    m_storeDir->setText(QDir(QStandardPaths::writableLocation(QStandardPaths::HomeLocation))
                            .absoluteFilePath(QStringLiteral("FileTransferTestUI/received")));
    m_browseDirBtn = new QPushButton(QStringLiteral("浏览"), serverGroup);
    m_serverBtn = new QPushButton(QStringLiteral("启动接收端"), serverGroup);
    m_openDirBtn = new QPushButton(QStringLiteral("打开目录"), serverGroup);
    m_serverState = new QLabel(QStringLiteral("未启动"), serverGroup);
    m_serverState->setMinimumWidth(160);

    serverLayout->addWidget(new QLabel(QStringLiteral("监听端口："), serverGroup));
    serverLayout->addWidget(m_listenPort);
    serverLayout->addWidget(new QLabel(QStringLiteral("接收目录："), serverGroup));
    serverLayout->addWidget(m_storeDir, 1);
    serverLayout->addWidget(m_browseDirBtn);
    serverLayout->addWidget(m_serverBtn);
    serverLayout->addWidget(m_openDirBtn);
    serverLayout->addWidget(m_serverState);
    root->addWidget(serverGroup);

    // 3) 文件选择区
    QGroupBox *fileGroup = new QGroupBox(QStringLiteral("待传输文件"), this);
    QVBoxLayout *fileLayout = new QVBoxLayout(fileGroup);
    m_drop = new DropFrame(fileGroup);
    m_fileList = new QListWidget(fileGroup);
    m_fileList->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_fileList->setMinimumHeight(90);
    m_pickBtn = new QPushButton(QStringLiteral("选择文件"), fileGroup);
    m_removeBtn = new QPushButton(QStringLiteral("移除选中"), fileGroup);
    m_clearListBtn = new QPushButton(QStringLiteral("清空列表"), fileGroup);
    QHBoxLayout *fileButtons = new QHBoxLayout();
    fileButtons->addWidget(m_pickBtn);
    fileButtons->addWidget(m_removeBtn);
    fileButtons->addWidget(m_clearListBtn);
    fileButtons->addStretch(1);
    fileLayout->addWidget(m_drop);
    fileLayout->addWidget(m_fileList, 1);
    fileLayout->addLayout(fileButtons);
    root->addWidget(fileGroup, 1);

    // 4) 控制按钮
    QHBoxLayout *controlLayout = new QHBoxLayout();
    m_startBtn = new QPushButton(QStringLiteral("开始传输"), this);
    m_pauseBtn = new QPushButton(QStringLiteral("暂停"), this);
    m_resumeBtn = new QPushButton(QStringLiteral("继续"), this);
    m_cancelBtn = new QPushButton(QStringLiteral("全部取消"), this);
    m_clearDoneBtn = new QPushButton(QStringLiteral("清空已完成"), this);
    controlLayout->addWidget(m_startBtn);
    controlLayout->addWidget(m_pauseBtn);
    controlLayout->addWidget(m_resumeBtn);
    controlLayout->addWidget(m_cancelBtn);
    controlLayout->addWidget(m_clearDoneBtn);
    controlLayout->addStretch(1);
    root->addLayout(controlLayout);

    // 5) 实时进度面板
    m_table = new QTableWidget(0, 7, this);
    m_table->setHorizontalHeaderLabels(QStringList() << QStringLiteral("文件名") << QStringLiteral("操作")
                                                     << QStringLiteral("大小") << QStringLiteral("进度")
                                                     << QStringLiteral("速度") << QStringLiteral("状态")
                                                     << QStringLiteral("信息"));
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->verticalHeader()->setVisible(false);
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Fixed);
    m_table->setColumnWidth(3, 170);
    m_table->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(5, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(6, QHeaderView::Stretch);
    m_table->setMinimumHeight(180);
    root->addWidget(m_table, 2);

    // 6) 结果日志
    QGroupBox *logGroup = new QGroupBox(QStringLiteral("结果日志"), this);
    QVBoxLayout *logLayout = new QVBoxLayout(logGroup);
    m_log = new QPlainTextEdit(logGroup);
    m_log->setReadOnly(true);
    QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    if (mono.family().isEmpty())
        mono.setFamily(QStringLiteral("Consolas"));
    m_log->setFont(mono);
    m_log->setMaximumBlockCount(5000);
    QHBoxLayout *logButtons = new QHBoxLayout();
    m_stats = new QLabel(QStringLiteral("总数 0 / 完成 0 / 失败 0 / 取消 0 / 总进度 0%"), logGroup);
    m_stats->setWordWrap(true);
    m_exportBtn = new QPushButton(QStringLiteral("导出日志"), logGroup);
    logButtons->addWidget(m_stats, 1);
    logButtons->addWidget(m_exportBtn);
    logLayout->addWidget(m_log, 1);
    logLayout->addLayout(logButtons);
    root->addWidget(logGroup, 1);

    // 信号连接
    connect(m_mode, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &BatchWindow::onModeChanged);
    connect(m_pickBtn, &QPushButton::clicked, this, &BatchWindow::onPickFiles);
    connect(m_removeBtn, &QPushButton::clicked, this, &BatchWindow::onRemoveSelected);
    connect(m_clearListBtn, &QPushButton::clicked, this, &BatchWindow::onClearList);
    connect(m_drop, &DropFrame::dropped, this, &BatchWindow::onDropped);
    connect(m_browseDirBtn, &QPushButton::clicked, this, &BatchWindow::onBrowseStoreDir);
    connect(m_serverBtn, &QPushButton::clicked, this, &BatchWindow::onToggleServer);
    connect(m_openDirBtn, &QPushButton::clicked, this, &BatchWindow::onOpenStoreDir);
    connect(m_startBtn, &QPushButton::clicked, this, &BatchWindow::onStartTransfer);
    connect(m_pauseBtn, &QPushButton::clicked, this, &BatchWindow::onPauseTransfer);
    connect(m_resumeBtn, &QPushButton::clicked, this, &BatchWindow::onResumeTransfer);
    connect(m_cancelBtn, &QPushButton::clicked, this, &BatchWindow::onCancelAll);
    connect(m_clearDoneBtn, &QPushButton::clicked, this, &BatchWindow::onClearFinished);
    connect(m_exportBtn, &QPushButton::clicked, this, &BatchWindow::exportLog);

    resize(1040, 780);
    setMinimumSize(900, 640);
}

void BatchWindow::applyModeUi()
{
    const bool send = m_mode->currentData().toString() == QLatin1String("send");
    m_pickBtn->setText(send ? QStringLiteral("选择文件") : QStringLiteral("添加远程文件"));
    m_drop->setHint(send
                        ? QStringLiteral("拖拽文件到此处，或点击“选择文件”")
                        : QStringLiteral("拖拽 .txt 文本列表到此处（每行一个远端路径），或点击“添加远程文件”"));
}

void BatchWindow::onModeChanged()
{
    applyModeUi();
    if (m_fileList->count() > 0) {
        m_fileList->clear();
        appendLog(QStringLiteral("模式已切换，待传输列表已清空"));
    }
    refreshButtons();
}

void BatchWindow::appendLog(const QString &text)
{
    m_log->appendPlainText(text);
    QScrollBar *bar = m_log->verticalScrollBar();
    bar->setValue(bar->maximum());
}

void BatchWindow::onLogLine(const QString &line)
{
    appendLog(line);
}

void BatchWindow::addSendItem(const QString &path)
{
    const QFileInfo info(path);
    if (!info.exists() || !info.isFile()) {
        appendLog(QStringLiteral("已跳过（不是本地文件）：%1").arg(path));
        return;
    }
    const QString absolute = info.absoluteFilePath();
    for (int i = 0; i < m_fileList->count(); ++i) {
        if (m_fileList->item(i)->data(Qt::UserRole).toString() == absolute) {
            appendLog(QStringLiteral("已跳过（重复文件）：%1").arg(info.fileName()));
            return;
        }
    }
    QListWidgetItem *item = new QListWidgetItem(info.fileName(), m_fileList);
    item->setData(Qt::UserRole, absolute);
    item->setToolTip(absolute);
}

void BatchWindow::addPullItem(const QString &remotePath)
{
    const QString trimmed = remotePath.trimmed();
    if (trimmed.isEmpty())
        return;
    for (int i = 0; i < m_fileList->count(); ++i) {
        if (m_fileList->item(i)->data(Qt::UserRole).toString() == trimmed) {
            appendLog(QStringLiteral("已跳过（重复远端路径）：%1").arg(trimmed));
            return;
        }
    }
    QListWidgetItem *item = new QListWidgetItem(trimmed, m_fileList);
    item->setData(Qt::UserRole, trimmed);
    item->setToolTip(trimmed);
}

void BatchWindow::onPickFiles()
{
    const bool send = m_mode->currentData().toString() == QLatin1String("send");
    if (send) {
        const QStringList files = QFileDialog::getOpenFileNames(
            this, QStringLiteral("选择要推送的文件"),
            QStandardPaths::writableLocation(QStandardPaths::HomeLocation));
        for (const QString &file : files)
            addSendItem(file);
        if (!files.isEmpty())
            refreshButtons();
        return;
    }

    const QString text = QInputDialog::getMultiLineText(
        this, QStringLiteral("添加远程文件"),
        QStringLiteral("每行一个远端相对路径（相对接收端 store-dir）："));
    const QStringList lines = text.split(QRegularExpression(QStringLiteral("[\r\n]")),
                                         Qt::SkipEmptyParts);
    for (const QString &line : lines)
        addPullItem(line);
    if (!lines.isEmpty())
        refreshButtons();
}

void BatchWindow::onRemoveSelected()
{
    const QList<QListWidgetItem *> selected = m_fileList->selectedItems();
    for (QListWidgetItem *item : selected)
        delete item;
    refreshButtons();
}

void BatchWindow::onClearList()
{
    m_fileList->clear();
    refreshButtons();
}

void BatchWindow::onDropped(const QStringList &paths, const QString &text)
{
    const bool send = m_mode->currentData().toString() == QLatin1String("send");
    if (send) {
        for (const QString &path : paths)
            addSendItem(path);
        if (paths.isEmpty() && !text.trimmed().isEmpty())
            appendLog(QStringLiteral("send 模式请拖入本地文件（而非文本路径）"));
        refreshButtons();
        return;
    }

    if (!paths.isEmpty()) {
        for (const QString &path : paths) {
            const QFileInfo info(path);
            if (info.exists() && info.isFile()) {
                const QString suffix = info.suffix().toLower();
                if (suffix == QLatin1String("txt") || suffix == QLatin1String("list")) {
                    const QStringList lines = readTextLines(path);
                    for (const QString &line : lines)
                        addPullItem(line);
                    appendLog(QStringLiteral("已从文本列表导入 %1 个远端路径：%2")
                                  .arg(lines.size())
                                  .arg(info.fileName()));
                } else {
                    addPullItem(path);
                }
            } else {
                addPullItem(path);
            }
        }
    }
    if (paths.isEmpty() && !text.trimmed().isEmpty()) {
        const QStringList lines = text.split(QRegularExpression(QStringLiteral("[\r\n]")),
                                             Qt::SkipEmptyParts);
        for (const QString &line : lines)
            addPullItem(line);
    }
    refreshButtons();
}

void BatchWindow::onBrowseStoreDir()
{
    const QString dir = QFileDialog::getExistingDirectory(
        this, QStringLiteral("选择接收目录"), m_storeDir->text());
    if (!dir.isEmpty())
        m_storeDir->setText(QDir::toNativeSeparators(dir));
}

void BatchWindow::onOpenStoreDir()
{
    const QString dirText = m_storeDir->text().trimmed();
    if (dirText.isEmpty()) {
        appendLog(QStringLiteral("接收目录为空"));
        return;
    }
    if (!QDir().mkpath(dirText)) {
        appendLog(QStringLiteral("无法创建接收目录：%1").arg(dirText));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(QDir(dirText).absolutePath()));
}

void BatchWindow::onToggleServer()
{
    if (m_server) {
        stopServer();
        return;
    }

    const QString dirText = m_storeDir->text().trimmed();
    if (dirText.isEmpty()) {
        appendLog(QStringLiteral("无法启动接收端：接收目录为空"));
        return;
    }
    const QString absDir = QDir(dirText).absolutePath();
    if (!QDir().mkpath(absDir)) {
        QMessageBox::warning(this, QStringLiteral("接收端启动失败"),
                             QStringLiteral("无法创建接收目录：%1").arg(absDir));
        appendLog(QStringLiteral("无法创建接收目录：%1").arg(absDir));
        return;
    }

    CliOptions options;
    options.listenAddress = QStringLiteral("0.0.0.0");
    options.listenPort = static_cast<quint16>(m_listenPort->value());
    options.storeDir = absDir;
    options.resume = true;
    options.overwrite = m_overwrite->isChecked();

    TransferServer *server = new TransferServer(options, this);
    QString error;
    if (!server->start(&error)) {
        delete server;
        QMessageBox::warning(this, QStringLiteral("接收端启动失败"), error);
        appendLog(error);
        return;
    }

    m_server = server;
    m_serverBtn->setText(QStringLiteral("停止接收端"));
    m_serverState->setText(QStringLiteral("运行中：端口 %1").arg(server->listeningPort()));
    m_listenPort->setEnabled(false);
    m_storeDir->setEnabled(false);
    m_browseDirBtn->setEnabled(false);
    appendLog(QStringLiteral("本地接收端已启动：端口 %1，接收目录 %2")
                  .arg(server->listeningPort())
                  .arg(QDir::toNativeSeparators(absDir)));
}

void BatchWindow::stopServer()
{
    if (!m_server)
        return;
    m_server->stop();
    delete m_server;
    m_server = nullptr;
    m_serverBtn->setText(QStringLiteral("启动接收端"));
    m_serverState->setText(QStringLiteral("未启动"));
    m_listenPort->setEnabled(true);
    m_storeDir->setEnabled(true);
    m_browseDirBtn->setEnabled(true);
    appendLog(QStringLiteral("本地接收端已停止"));
}

void BatchWindow::onStartTransfer()
{
    if (m_manager->isRunning()) {
        appendLog(QStringLiteral("批量仍在进行，请等待完成或点击“全部取消”"));
        return;
    }

    const QString host = m_host->text().trimmed();
    if (host.isEmpty()) {
        appendLog(QStringLiteral("无法开始：目标主机为空"));
        m_host->setFocus();
        return;
    }
    if (m_fileList->count() == 0) {
        appendLog(QStringLiteral("无法开始：请先添加待传输文件"));
        return;
    }

    const bool send = m_mode->currentData().toString() == QLatin1String("send");
    QString pullDir;
    if (!send) {
        pullDir = m_storeDir->text().trimmed();
        if (pullDir.isEmpty()) {
            appendLog(QStringLiteral("无法开始：接收目录为空"));
            return;
        }
        if (!QDir().mkpath(pullDir)) {
            appendLog(QStringLiteral("无法开始：无法创建接收目录 %1").arg(pullDir));
            return;
        }
        pullDir = QDir(pullDir).absolutePath();
    }

    BatchConfig config;
    config.host = host;
    config.port = static_cast<quint16>(m_port->value());
    config.overwrite = m_overwrite->isChecked();
    config.resume = m_resume->isChecked();
    config.timeoutSecs = m_timeout->value();
    config.maxConcurrent = m_concurrent->value();
    m_manager->setConfig(config);

    if (send) {
        for (int i = 0; i < m_fileList->count(); ++i) {
            const QString path = m_fileList->item(i)->data(Qt::UserRole).toString();
            m_manager->enqueueSend(path, QFileInfo(path).fileName());
        }
    } else {
        for (int i = 0; i < m_fileList->count(); ++i) {
            const QString remote = m_fileList->item(i)->data(Qt::UserRole).toString();
            m_manager->enqueuePull(remote, pullDir);
        }
    }

    m_manager->start();
    refreshButtons();
    refreshStats();
}

void BatchWindow::onPauseTransfer()
{
    m_manager->pauseAll();
    refreshButtons();
    refreshStats();
}

void BatchWindow::onResumeTransfer()
{
    m_manager->resumeAll();
    refreshButtons();
    refreshStats();
}

void BatchWindow::onCancelAll()
{
    m_manager->cancelAll();
    refreshButtons();
    refreshStats();
}

void BatchWindow::onClearFinished()
{
    m_manager->clearFinished();
    rebuildTable();
    refreshButtons();
    refreshStats();
}

int BatchWindow::rowFor(const QString &id) const
{
    return m_rows.value(id, -1);
}

void BatchWindow::onTaskAdded(const QString &id)
{
    if (rowFor(id) >= 0)
        return;

    const int row = m_table->rowCount();
    m_table->insertRow(row);
    for (int column = 0; column < m_table->columnCount(); ++column) {
        QTableWidgetItem *item = new QTableWidgetItem();
        m_table->setItem(row, column, item);
    }
    QProgressBar *bar = new QProgressBar(m_table);
    bar->setRange(0, 100);
    bar->setValue(0);
    bar->setTextVisible(true);
    bar->setMinimumHeight(18);
    m_table->setCellWidget(row, 3, bar);

    m_rows.insert(id, row);
    m_bars.insert(id, bar);
    updateRow(id, true);
    refreshButtons();
    refreshStats();
}

void BatchWindow::rebuildTable()
{
    m_rows.clear();
    m_bars.clear();
    m_table->clearContents();
    m_table->setRowCount(0);
    const QList<BatchTask> tasks = m_manager->tasks();
    for (const BatchTask &task : tasks) {
        const int row = m_table->rowCount();
        m_table->insertRow(row);
        for (int column = 0; column < m_table->columnCount(); ++column) {
            QTableWidgetItem *item = new QTableWidgetItem();
            m_table->setItem(row, column, item);
        }
        QProgressBar *bar = new QProgressBar(m_table);
        bar->setRange(0, 100);
        bar->setValue(0);
        bar->setMinimumHeight(18);
        m_table->setCellWidget(row, 3, bar);
        m_rows.insert(task.id, row);
        m_bars.insert(task.id, bar);
        updateRow(task.id, true);
    }
    refreshButtons();
    refreshStats();
}

QString BatchWindow::statusText(BatchTaskStatus status)
{
    switch (status) {
    case BatchTaskStatus::Waiting:
        return QStringLiteral("等待");
    case BatchTaskStatus::Running:
        return QStringLiteral("传输中");
    case BatchTaskStatus::Paused:
        return QStringLiteral("已暂停");
    case BatchTaskStatus::Completed:
        return QStringLiteral("已完成");
    case BatchTaskStatus::Failed:
        return QStringLiteral("失败");
    case BatchTaskStatus::Cancelled:
        return QStringLiteral("已取消");
    }
    return QStringLiteral("未知");
}

QColor BatchWindow::statusColor(BatchTaskStatus status)
{
    switch (status) {
    case BatchTaskStatus::Waiting:
        return QColor(0x80, 0x80, 0x80);
    case BatchTaskStatus::Running:
        return QColor(0x15, 0x65, 0xC0);
    case BatchTaskStatus::Paused:
        return QColor(0xE6, 0x51, 0x00);
    case BatchTaskStatus::Completed:
        return QColor(0x2E, 0x7D, 0x32);
    case BatchTaskStatus::Failed:
        return QColor(0xC6, 0x28, 0x28);
    case BatchTaskStatus::Cancelled:
        return QColor(0x61, 0x61, 0x61);
    }
    return QColor(0x00, 0x00, 0x00);
}

QString BatchWindow::formatBytes(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024LL * 1024)
        return QStringLiteral("%1 KB").arg(QString::number(bytes / 1024.0, 'f', 1));
    if (bytes < 1024LL * 1024 * 1024)
        return QStringLiteral("%1 MB").arg(QString::number(bytes / 1048576.0, 'f', 1));
    return QStringLiteral("%1 GB").arg(QString::number(bytes / 1073741824.0, 'f', 1));
}

QString BatchWindow::formatSpeed(double bps)
{
    if (bps <= 0.0)
        return QStringLiteral("0 B/s");
    if (bps < 1024.0)
        return QStringLiteral("%1 B/s").arg(QString::number(bps, 'f', 0));
    if (bps < 1024.0 * 1024.0)
        return QStringLiteral("%1 KB/s").arg(QString::number(bps / 1024.0, 'f', 1));
    return QStringLiteral("%1 MB/s").arg(QString::number(bps / 1048576.0, 'f', 2));
}

QString BatchWindow::sizeText(const BatchTask &task) const
{
    if (task.op == QLatin1String("send") || task.size > 0)
        return formatBytes(task.size);
    if (task.status == BatchTaskStatus::Completed || task.status == BatchTaskStatus::Failed
        || task.status == BatchTaskStatus::Cancelled)
        return formatBytes(0);
    return QStringLiteral("待定");
}

void BatchWindow::updateRow(const QString &id, bool full)
{
    const int row = rowFor(id);
    if (row < 0)
        return;
    const BatchTask task = m_manager->task(id);
    if (task.id.isEmpty())
        return;

    const QString name = task.op == QLatin1String("pull")
                             ? QFileInfo(task.remotePath).fileName()
                             : QFileInfo(task.localPath).fileName();
    if (QTableWidgetItem *item = m_table->item(row, 0)) {
        item->setText(name.isEmpty() ? task.remotePath : name);
        item->setToolTip(task.op == QLatin1String("pull") ? task.remotePath : task.localPath);
    }
    if (QTableWidgetItem *item = m_table->item(row, 1))
        item->setText(task.op);
    if (QTableWidgetItem *item = m_table->item(row, 2))
        item->setText(sizeText(task));
    if (QTableWidgetItem *item = m_table->item(row, 4))
        item->setText(task.status == BatchTaskStatus::Running ? formatSpeed(task.speedBps)
                                                              : QStringLiteral("-"));
    if (QTableWidgetItem *item = m_table->item(row, 5)) {
        item->setText(statusText(task.status));
        item->setForeground(statusColor(task.status));
    }
    if (QTableWidgetItem *item = m_table->item(row, 6)) {
        item->setText(task.message);
        item->setForeground(task.status == BatchTaskStatus::Failed
                                ? statusColor(BatchTaskStatus::Failed)
                                : statusColor(task.status));
    }

    if (QProgressBar *bar = m_bars.value(id, nullptr)) {
        const QColor color = statusColor(task.status);
        bar->setStyleSheet(QStringLiteral(
                               "QProgressBar{border:1px solid #b0b0b0;border-radius:3px;"
                               "text-align:center;}QProgressBar::chunk{background-color:%1;}")
                               .arg(color.name()));
    }
    if (full)
        updateProgressCell(id, task.transferred, task.size);
}

void BatchWindow::updateProgressCell(const QString &id, qint64 transferred, qint64 total)
{
    QProgressBar *bar = m_bars.value(id, nullptr);
    if (!bar)
        return;
    int percent = 0;
    if (total > 0)
        percent = static_cast<int>(qMin<qint64>(100, (transferred * 100) / total));
    bar->setValue(percent);
    bar->setFormat(QStringLiteral("%1%").arg(percent));
}

void BatchWindow::onTaskUpdated(const QString &id)
{
    updateRow(id, true);
    refreshStateAfterChange();
}

void BatchWindow::onTaskProgress(const QString &id, qint64 transferred, qint64 total, double bps)
{
    updateProgressCell(id, transferred, total);
    const int row = rowFor(id);
    if (row < 0)
        return;
    const BatchTask task = m_manager->task(id);
    if (QTableWidgetItem *item = m_table->item(row, 2))
        item->setText(total > 0 ? formatBytes(total) : sizeText(task));
    if (QTableWidgetItem *item = m_table->item(row, 4)) {
        item->setText(task.status == BatchTaskStatus::Running ? formatSpeed(bps)
                                                              : QStringLiteral("-"));
    }
    refreshStateAfterChange();
}

void BatchWindow::onTaskFinished(const QString &id, int, const QString &)
{
    updateRow(id, true);
    refreshStateAfterChange();
}

void BatchWindow::refreshStateAfterChange()
{
    refreshStats();
    refreshButtons();
}

void BatchWindow::onBatchFinished(int completed, int failed, int cancelled)
{
    appendLog(QStringLiteral("批量结束：完成 %1 / 失败 %2 / 取消 %3")
                  .arg(completed)
                  .arg(failed)
                  .arg(cancelled));
    refreshStats();
    refreshButtons();
}

void BatchWindow::refreshSpeeds()
{
    const QList<BatchTask> tasks = m_manager->tasks();
    for (const BatchTask &task : tasks) {
        const int row = rowFor(task.id);
        if (row < 0)
            continue;
        if (QTableWidgetItem *item = m_table->item(row, 4)) {
            item->setText(task.status == BatchTaskStatus::Running ? formatSpeed(task.speedBps)
                                                                  : QStringLiteral("-"));
        }
    }
    refreshStats();
}

void BatchWindow::refreshStats()
{
    const QList<BatchTask> tasks = m_manager->tasks();
    int total = tasks.size();
    int completed = 0;
    int failed = 0;
    int cancelled = 0;
    qint64 sumSize = 0;
    qint64 sumTransferred = 0;
    QString firstError;
    for (const BatchTask &task : tasks) {
        switch (task.status) {
        case BatchTaskStatus::Completed:
            ++completed;
            break;
        case BatchTaskStatus::Failed:
            ++failed;
            if (firstError.isEmpty())
                firstError = task.message;
            break;
        case BatchTaskStatus::Cancelled:
            ++cancelled;
            break;
        default:
            break;
        }
        if (task.size > 0) {
            sumSize += task.size;
            sumTransferred += qMin<qint64>(task.transferred, task.size);
        }
    }
    const int percent = sumSize > 0 ? static_cast<int>((sumTransferred * 100) / sumSize) : 0;

    QString text = QStringLiteral("总数 %1 / 完成 %2 / 失败 %3 / 取消 %4 / 总进度 %5%")
                       .arg(total)
                       .arg(completed)
                       .arg(failed)
                       .arg(cancelled)
                       .arg(percent);
    if (!firstError.isEmpty()) {
        text += QStringLiteral("\n首个失败：%1")
                    .arg(m_stats->fontMetrics().elidedText(firstError, Qt::ElideRight, 520));
    }
    m_stats->setText(text);
}

void BatchWindow::refreshButtons()
{
    const QList<BatchTask> tasks = m_manager->tasks();
    bool hasRunning = false;
    bool hasWaiting = false;
    bool hasPaused = false;
    bool hasFinished = false;
    for (const BatchTask &task : tasks) {
        switch (task.status) {
        case BatchTaskStatus::Running:
            hasRunning = true;
            break;
        case BatchTaskStatus::Waiting:
            hasWaiting = true;
            break;
        case BatchTaskStatus::Paused:
            hasPaused = true;
            break;
        case BatchTaskStatus::Completed:
        case BatchTaskStatus::Failed:
        case BatchTaskStatus::Cancelled:
            hasFinished = true;
            break;
        }
    }

    m_startBtn->setEnabled(!m_manager->isRunning());
    m_pauseBtn->setEnabled(m_manager->isRunning() && !m_manager->isPaused() && hasRunning);
    m_resumeBtn->setEnabled(m_manager->isRunning() && m_manager->isPaused());
    m_cancelBtn->setEnabled(hasRunning || hasWaiting || hasPaused);
    m_clearDoneBtn->setEnabled(hasFinished);
    m_pickBtn->setEnabled(!m_manager->isRunning());
    m_removeBtn->setEnabled(!m_manager->isRunning() && m_fileList->count() > 0);
    m_clearListBtn->setEnabled(!m_manager->isRunning() && m_fileList->count() > 0);
}

void BatchWindow::exportLog()
{
    const QString suggested = QDir(QStandardPaths::writableLocation(QStandardPaths::DesktopLocation))
                                  .absoluteFilePath(QStringLiteral("batch-transfer-log.txt"));
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("导出日志"), suggested,
                                                     QStringLiteral("文本文件 (*.txt)"));
    if (path.isEmpty())
        return;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        appendLog(QStringLiteral("导出日志失败：%1").arg(file.errorString()));
        return;
    }
    file.write(m_log->toPlainText().toUtf8());
    file.close();
    appendLog(QStringLiteral("日志已导出：%1").arg(QDir::toNativeSeparators(path)));
}

void BatchWindow::closeEvent(QCloseEvent *event)
{
    if (m_manager)
        m_manager->cancelAll();
    stopServer();
    event->accept();
}
