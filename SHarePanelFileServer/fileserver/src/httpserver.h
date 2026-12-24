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
struct HttpRequest;
class HttpResponseSink;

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

    /** 旧 QTcpSocket 与 Drogon 并行栈共用的路由分发器 */
    void dispatch(HttpResponseSink &sink, const HttpRequest &request,
                  const QByteArray &pending);

#if defined(SP_ENABLE_DROGON_WEB) && defined(__linux__)
    /** 启动 Drogon 并行 HTTP 端口（0=关闭）；旧 HTTP/二进制协议保持不变。 */
    bool startDrogonUpgrade(quint16 port, const QString &host, QString *error = nullptr);
#endif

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
