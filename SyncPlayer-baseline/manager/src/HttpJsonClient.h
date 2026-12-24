#pragma once

#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QString>

namespace syncplayer::manager {

// 客户端侧的最小 HTTP 客户端：同步 JSON 请求 + 分片文件上传/下载。
// 分片大小控制在 512KB，避免管理端 HttpServer 的请求体上限。
class HttpJsonClient {
public:
    HttpJsonClient(QString host, quint16 port, QString token);
    void configure(const QString& host, quint16 port, const QString& token);

    QJsonObject postJson(const QString& path, const QJsonObject& body, int timeoutMs = 5000);
    bool uploadFile(const QString& localPath, const QString& remotePath, QString* error);
    bool downloadFile(const QString& remotePath, const QString& localPath, QString* error);

private:
    QByteArray get(const QString& path, int timeoutMs, int* status, QString* error);
    QByteArray post(const QString& path, const QByteArray& body, const QByteArray& contentType,
                    int timeoutMs, int* status, QString* error);

    QString baseUrl_;
    QString token_;
    QNetworkAccessManager manager_;
};

} // namespace syncplayer::manager
