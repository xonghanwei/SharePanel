#pragma once

#include <QJsonObject>
#include <QJsonArray>
#include <QString>

#include <memory>
#include <functional>

#include "ManagerConfig.h"
#include "SharedFileStore.h"
#include "syncplayer/http/HttpServer.h"

namespace syncplayer::manager {

class ClientService;

// 设备端本地 Web 页面：文件上传/下载、程序升级、配置文件编辑。
class ClientWebServer {
public:
    ClientWebServer(ClientService& service, ManagerConfig config);
    ~ClientWebServer();

    bool start(QString* error);
    void stop();
    quint16 port() const { return port_; }
    // 素材同步状态由文件服务提供，展示在“素材/灯光”页面内。
    void setSyncProvider(std::function<QJsonObject()> status,
                         std::function<void()> refresh);

private:
    http::HttpResponse handle(const http::HttpRequest& request);
    bool authorized(const http::HttpRequest& request) const;
    http::HttpResponse indexHtml() const;
    QJsonObject appsJson() const;
    SharedFileStore* storeFor(const QString& kind, QString* error);
    QString playerConfigPath() const;
    QString playerConfigPathForRole(const QString& role) const;
    QString configPathForApp(const ManagedAppConfig& app) const;
    const ManagedAppConfig* currentApp() const;
    QString actionLogPath() const;
    void appendActionLog(const QJsonObject& entry) const;
    QJsonArray recentActionLogs(int limit) const;

    ClientService& service_;
    ManagerConfig config_;
    SharedFileStore files_;       // 通用/升级包目录
    SharedFileStore materials_;   // 素材文件
    SharedFileStore lighting_;    // 灯光文件
    QHash<QString, qint64> durationCache_;  // 路径+时间+大小 -> 时长(微秒)
    std::function<QJsonObject()> syncStatus_;
    std::function<void()> syncRefresh_;
    std::unique_ptr<http::HttpServer> server_;
    quint16 port_ = 0;
};

} // namespace syncplayer::manager
