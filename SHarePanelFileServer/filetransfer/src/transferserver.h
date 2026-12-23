#pragma once

#include <QObject>

#include "clioptions.h"

class QTcpServer;

/** 文件接收服务：在 --listen-port 上监听，每个连接交给独立的 TransferSession 处理 */
class TransferServer : public QObject
{
    Q_OBJECT
public:
    explicit TransferServer(const CliOptions &options, QObject *parent = nullptr);

    bool start(QString *error);
    bool isListening() const;
    quint16 listeningPort() const;
    void stop();

    /** 供内部会话回传事件（转发为信号，UI/测试均可订阅） */
    void notifySessionProgress(const QString &fileName, qint64 transferred, qint64 total);
    void notifyFileCompleted(const QString &fileName, qint64 size, const QString &status,
                             const QString &checksum);
    void notifySessionEvent(const QString &text);

signals:
    /** 文件传输进度实时更新信号：百分比 = transferred / total */
    void sessionProgress(const QString &fileName, qint64 transferred, qint64 total);
    /** 单文件传输完成信号：status ∈ 成功/失败/跳过，checksum ∈ 一致/不一致/未校验 */
    void fileCompleted(const QString &fileName, qint64 size, const QString &status,
                       const QString &checksum);
    /** 关键节点事件（连接建立、开始收发、同名文件处理、校验结果等），供 UI 日志区展示 */
    void sessionEvent(const QString &text);

private slots:
    void onNewConnection();

private:
    const CliOptions m_options;
    QTcpServer *m_server = nullptr;
};
