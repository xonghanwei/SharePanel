#pragma once

#include <QFrame>
#include <QHash>
#include <QStringList>
#include <QWidget>

#include "batchtransfer.h"

class QCheckBox;
class QColor;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTimer;
class QDropEvent;
class QDragEnterEvent;
class QDragMoveEvent;
class TransferServer;

/** 拖拽接收区：send 模式接收本地文件，pull 模式接收文本列表 */
class DropFrame : public QFrame
{
    Q_OBJECT
public:
    explicit DropFrame(QWidget *parent = nullptr);

    void setHint(const QString &text);

signals:
    void dropped(const QStringList &paths, const QString &text);

protected:
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    QLabel *m_hint = nullptr;
};

/** 多文件批量传输测试窗口 */
class BatchWindow : public QWidget
{
    Q_OBJECT
public:
    explicit BatchWindow(QWidget *parent = nullptr);
    ~BatchWindow() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onModeChanged();
    void onPickFiles();
    void onRemoveSelected();
    void onClearList();
    void onDropped(const QStringList &paths, const QString &text);

    void onToggleServer();
    void onBrowseStoreDir();
    void onOpenStoreDir();

    void onStartTransfer();
    void onPauseTransfer();
    void onResumeTransfer();
    void onCancelAll();
    void onClearFinished();

    void onTaskAdded(const QString &id);
    void onTaskUpdated(const QString &id);
    void onTaskProgress(const QString &id, qint64 transferred, qint64 total, double bps);
    void onTaskFinished(const QString &id, int status, const QString &message);
    void onBatchFinished(int completed, int failed, int cancelled);
    void onLogLine(const QString &line);

    void refreshSpeeds();
    void exportLog();

private:
    void buildUi();
    void applyModeUi();
    void refreshButtons();
    void refreshStats();
    void refreshStateAfterChange();
    void rebuildTable();

    void addSendItem(const QString &path);
    void addPullItem(const QString &remotePath);
    void appendLog(const QString &text);
    QStringList pullRemotePaths() const;
    BatchTaskStatus statusOf(const QString &id) const;
    int rowFor(const QString &id) const;
    void updateRow(const QString &id, bool full);
    void updateProgressCell(const QString &id, qint64 transferred, qint64 total);
    void stopServer();
    QString sizeText(const BatchTask &task) const;
    static QString statusText(BatchTaskStatus status);
    static QColor statusColor(BatchTaskStatus status);
    static QString formatBytes(qint64 bytes);
    static QString formatSpeed(double bps);

    QComboBox *m_mode = nullptr;
    QLineEdit *m_host = nullptr;
    QSpinBox *m_port = nullptr;
    QSpinBox *m_concurrent = nullptr;
    QSpinBox *m_timeout = nullptr;
    QCheckBox *m_overwrite = nullptr;
    QCheckBox *m_resume = nullptr;

    QSpinBox *m_listenPort = nullptr;
    QLineEdit *m_storeDir = nullptr;
    QPushButton *m_browseDirBtn = nullptr;
    QPushButton *m_serverBtn = nullptr;
    QLabel *m_serverState = nullptr;
    QPushButton *m_openDirBtn = nullptr;

    DropFrame *m_drop = nullptr;
    QListWidget *m_fileList = nullptr;
    QPushButton *m_pickBtn = nullptr;
    QPushButton *m_removeBtn = nullptr;
    QPushButton *m_clearListBtn = nullptr;

    QPushButton *m_startBtn = nullptr;
    QPushButton *m_pauseBtn = nullptr;
    QPushButton *m_resumeBtn = nullptr;
    QPushButton *m_cancelBtn = nullptr;
    QPushButton *m_clearDoneBtn = nullptr;

    QTableWidget *m_table = nullptr;
    QPlainTextEdit *m_log = nullptr;
    QLabel *m_stats = nullptr;
    QPushButton *m_exportBtn = nullptr;

    BatchTransferManager *m_manager = nullptr;
    TransferServer *m_server = nullptr;
    QTimer *m_speedTimer = nullptr;

    QHash<QString, int> m_rows;
    QHash<QString, QProgressBar *> m_bars;
};
