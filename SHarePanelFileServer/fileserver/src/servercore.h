#pragma once

#include <QAtomicInteger>
#include <QTcpServer>

#include "serverconfig.h"

class QThreadPool;
class FileLockRegistry;

/**
 * 监听核心：主线程只负责 accept 与准入，业务处理全部交给入站线程池。
 * 采用 Qt Threaded Fortune Server 模式：只把 socket 描述符交给工作线程，
 * 由工作线程创建 QTcpSocket 并 setSocketDescriptor。
 */
class ServerCore : public QTcpServer
{
public:
    ServerCore(const ServerConfig &config, FileLockRegistry *locks, QObject *parent = nullptr);
    ~ServerCore() override;

    bool start(QString *error);
    void stop();

    int activeInbound() const;
    const TransferStats &stats() const { return m_stats; }
    /** 出站任务与入站会话共用同一份统计 */
    TransferStats *statsPtr() { return &m_stats; }
    QString listenDescription() const;

protected:
    void incomingConnection(qintptr socketDescriptor) override;

private:
    void rejectConnection(qintptr socketDescriptor);

    ServerConfig m_config;
    FileLockRegistry *m_locks = nullptr;
    QThreadPool *m_inboundPool = nullptr;
    QAtomicInteger<int> m_activeInbound;
    QAtomicInteger<int> m_shutdown;
    TransferStats m_stats;
    bool m_listening = false;
};
