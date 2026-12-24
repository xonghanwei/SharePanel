#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>

#include <memory>

#include "ClientRegistry.h"
#include "ManagerConfig.h"
#include "SharedFileStore.h"
#include "syncplayer/http/HttpServer.h"

namespace syncplayer::manager {

// 管理端核心：客户端注册表 + 共享文件库 + 管理 HTTP API（素材由独立 fileserver 提供）。
class ManagerService final : public QObject {
    Q_OBJECT

public:
    explicit ManagerService(ManagerConfig config, QObject* parent = nullptr);
    ~ManagerService() override;

    bool start(QString* error);
    void stop();

    QJsonObject clientSnapshot() const { return registry_.snapshot(); }
    QString enqueueCommand(const QString& deviceId, const QString& type,
                           const QJsonObject& payload, QString* error);
    QString importSharedFile(const QString& sourcePath, QString* error);
    QJsonObject sharedFiles() const { return shared_.list(); }
    QString sharedRoot() const { return shared_.root(); }
    const ManagerConfig& config() const noexcept { return config_; }
    quint16 httpPort() const { return httpPort_; }

signals:
    void logMessage(const QString& text);

private:
    http::HttpResponse handle(const http::HttpRequest& request);
    http::HttpResponse handleApi(const http::HttpRequest& request);
    bool authorized(const http::HttpRequest& request) const;
    void log(const QString& text);

    ManagerConfig config_;
    ClientRegistry registry_;
    SharedFileStore shared_;
    // 客户端上传到管理端的文件单独落在 downloadRoot，避免污染共享库。
    SharedFileStore downloads_;

    std::unique_ptr<http::HttpServer> http_;

    bool started_ = false;
    quint16 httpPort_ = 0;
};

} // namespace syncplayer::manager
