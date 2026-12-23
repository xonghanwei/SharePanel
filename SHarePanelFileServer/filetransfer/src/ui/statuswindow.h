#pragma once

#include <QMainWindow>

class QLabel;
class QProgressBar;
class QPlainTextEdit;

/**
 * --ui 模式下的传输状态窗口：
 * 实时展示监听状态、当前文件进度（进度条 + 字节数）与全部关键节点日志。
 * 窗口内容完全由 TransferServer/TransferClient 的信号驱动，控制台日志不受影响。
 */
class StatusWindow : public QMainWindow
{
    Q_OBJECT
public:
    explicit StatusWindow(QWidget *parent = nullptr);

    void setListenInfo(const QString &text);
    void appendLog(const QString &line);
    void showProgress(const QString &fileName, qint64 transferred, qint64 total);
    void showFileDone(const QString &fileName, qint64 size, const QString &status,
                      const QString &checksum);

private:
    static QString formatBytes(qint64 bytes);

    QLabel *m_listenLabel = nullptr;
    QLabel *m_currentLabel = nullptr;
    QProgressBar *m_progress = nullptr;
    QPlainTextEdit *m_log = nullptr;
};
