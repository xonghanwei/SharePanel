#include "statuswindow.h"

#include <QDateTime>
#include <QLabel>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QVBoxLayout>
#include <QWidget>

StatusWindow::StatusWindow(QWidget *parent)
    : QMainWindow(parent)
{
    setWindowTitle(QStringLiteral("文件传输状态"));
    resize(640, 420);

    auto *central = new QWidget(this);
    auto *layout = new QVBoxLayout(central);

    m_listenLabel = new QLabel(QStringLiteral("监听状态：--"), central);
    m_currentLabel = new QLabel(QStringLiteral("当前任务：空闲"), central);

    m_progress = new QProgressBar(central);
    m_progress->setRange(0, 1000);
    m_progress->setValue(0);
    m_progress->setFormat(QStringLiteral("%p%"));

    m_log = new QPlainTextEdit(central);
    m_log->setReadOnly(true);

    layout->addWidget(m_listenLabel);
    layout->addWidget(m_currentLabel);
    layout->addWidget(m_progress);
    layout->addWidget(m_log, 1);
    setCentralWidget(central);
}

void StatusWindow::setListenInfo(const QString &text)
{
    m_listenLabel->setText(QStringLiteral("监听状态：%1").arg(text));
    appendLog(text);
}

void StatusWindow::appendLog(const QString &line)
{
    m_log->appendPlainText(QStringLiteral("[%1] %2")
                               .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")),
                                    line));
}

void StatusWindow::showProgress(const QString &fileName, qint64 transferred, qint64 total)
{
    const double percent = total > 0 ? transferred * 100.0 / total : 100.0;
    m_currentLabel->setText(QStringLiteral("当前任务：%1  %2%（%3 / %4）")
                                .arg(fileName)
                                .arg(percent, 0, 'f', 1)
                                .arg(formatBytes(transferred), formatBytes(total)));
    m_progress->setValue(total > 0 ? static_cast<int>(transferred * 1000 / total) : 1000);
}

void StatusWindow::showFileDone(const QString &fileName, qint64 size, const QString &status,
                                const QString &checksum)
{
    appendLog(QStringLiteral("[FILE_DONE] file=%1 size=%2 status=%3 sha256=%4")
                  .arg(fileName)
                  .arg(size)
                  .arg(status, checksum));
    m_currentLabel->setText(QStringLiteral("当前任务：空闲（上一文件 %1：%2）").arg(fileName, status));
}

QString StatusWindow::formatBytes(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024LL * 1024)
        return QStringLiteral("%1 KB").arg(QString::number(bytes / 1024.0, 'f', 1));
    if (bytes < 1024LL * 1024 * 1024)
        return QStringLiteral("%1 MB").arg(QString::number(bytes / 1048576.0, 'f', 1));
    return QStringLiteral("%1 GB").arg(QString::number(bytes / 1073741824.0, 'f', 1));
}
