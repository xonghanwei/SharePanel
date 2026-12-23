#pragma once

#include <QAtomicInteger>
#include <QMutex>
#include <QThread>

#include "nodeconfig.h"
#include "serverconfig.h"

class Discovery;
class QThreadPool;
class SeedMaintainer;
class TransferManager;

/**
 * 浏览器访问入口（HTTP/1.1，局域网内免鉴权）：
 *   GET  /               内嵌网页（目录浏览 / 下载 / 上传）
 *   GET  /api/list?path= 目录清单 JSON
 *   GET  /download?path= 下载文件
 *   POST /upload?dir=&name=  请求体即文件内容，落盘走 .part + 原子替换
 *
 * accept 循环跑在独立线程的原生 socket 上（不经 Qt 事件循环）：
 * 安卓切到浏览器后 Qt 主循环会被系统暂停，若用 QTcpServer 会停止接受新连接。
 * 每个连接仍交给工作线程阻塞处理，响应后关闭。
 */
class HttpServer : public QThread
{
    Q_OBJECT

public:
    explicit HttpServer(const ServerConfig &config, QObject *parent = nullptr);
    ~HttpServer() override;

    bool start(QString *error);
    void stop();

    QString listenDescription() const;

    /** 工作线程入口（由 ConnectionTask 调用） */
    void handleConnection(qintptr descriptor);

protected:
    void run() override;

private:
    ServerConfig m_config;
    NodeConfig m_node;
    Discovery *m_discovery = nullptr;
    SeedMaintainer *m_seedMaintainer = nullptr;
    TransferManager *m_transfers = nullptr;
    QThreadPool *m_pool = nullptr;
    QMutex m_mutex;
    qintptr m_listenFd = -1;
    QAtomicInteger<int> m_stop;
    QAtomicInteger<int> m_active;
};
