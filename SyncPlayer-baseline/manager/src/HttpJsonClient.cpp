#include "HttpJsonClient.h"

#include <QEventLoop>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

namespace syncplayer::manager {

namespace {

constexpr int kChunkSize = 512 * 1024;

QString encodedPath(const QString& path)
{
    // 保留 '/'，避免部分 Qt 版本在 URL 解析时把 %2F 解码成意外字符。
    return QString::fromLatin1(QUrl::toPercentEncoding(path, "/"));
}

} // namespace

HttpJsonClient::HttpJsonClient(QString host, quint16 port, QString token)
    : baseUrl_(QStringLiteral("http://%1:%2").arg(host).arg(port))
    , token_(std::move(token))
{
}

void HttpJsonClient::configure(const QString& host, quint16 port, const QString& token)
{
    baseUrl_ = QStringLiteral("http://%1:%2").arg(host).arg(port);
    token_ = token;
}

QByteArray HttpJsonClient::get(const QString& path, int timeoutMs, int* status,
                               QString* error)
{
    QNetworkRequest request(QUrl(baseUrl_ + path));
    if (!token_.isEmpty()) {
        request.setRawHeader("Authorization",
                             QStringLiteral("Bearer %1").arg(token_).toUtf8());
    }
    QNetworkReply* reply = manager_.get(request);
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    loop.exec();
    if (!reply->isFinished()) {
        reply->abort();
    }
    const QByteArray data = reply->isOpen() ? reply->readAll() : QByteArray();
    if (status != nullptr) {
        *status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    }
    if (reply->error() != QNetworkReply::NoError && reply->error() != QNetworkReply::TimeoutError) {
        if (error != nullptr) {
            *error = reply->errorString();
        }
    }
    reply->deleteLater();
    return data;
}

QByteArray HttpJsonClient::post(const QString& path, const QByteArray& body,
                                const QByteArray& contentType, int timeoutMs, int* status,
                                QString* error)
{
    QNetworkRequest request(QUrl(baseUrl_ + path));
    request.setHeader(QNetworkRequest::ContentTypeHeader, contentType);
    if (!token_.isEmpty()) {
        request.setRawHeader("Authorization",
                             QStringLiteral("Bearer %1").arg(token_).toUtf8());
    }
    QNetworkReply* reply = manager_.post(request, body);
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    loop.exec();
    if (!reply->isFinished()) {
        reply->abort();
    }
    const QByteArray data = reply->isOpen() ? reply->readAll() : QByteArray();
    if (status != nullptr) {
        *status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    }
    if (reply->error() != QNetworkReply::NoError && reply->error() != QNetworkReply::TimeoutError) {
        if (error != nullptr) {
            *error = reply->errorString();
        }
    }
    reply->deleteLater();
    return data;
}

QJsonObject HttpJsonClient::postJson(const QString& path, const QJsonObject& body,
                                     int timeoutMs)
{
    QString error;
    int status = 0;
    const QByteArray data = post(
        path, QJsonDocument(body).toJson(QJsonDocument::Compact), "application/json",
        timeoutMs, &status, &error);
    if (data.isEmpty()) {
        QJsonObject result;
        result.insert(QStringLiteral("ok"), false);
        result.insert(QStringLiteral("detail"), error);
        return result;
    }
    return QJsonDocument::fromJson(data).object();
}

bool HttpJsonClient::uploadFile(const QString& localPath, const QString& remotePath,
                                QString* error)
{
    QFile file(localPath);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error != nullptr) {
            *error = QStringLiteral("无法读取本地文件: %1").arg(localPath);
        }
        return false;
    }
    qint64 offset = 0;
    while (true) {
        const QByteArray chunk = file.read(kChunkSize);
        if (chunk.isEmpty() && offset > 0) {
            break;
        }
        const QString path = QStringLiteral("/api/v1/files/upload?path=%1&offset=%2")
                                 .arg(encodedPath(remotePath))
                                 .arg(offset);
        int status = 0;
        const QByteArray response =
            post(path, chunk, "application/octet-stream", 30000, &status, error);
        if (status != 200) {
            if (error != nullptr && error->isEmpty()) {
                *error = QStringLiteral("上传失败，HTTP %1").arg(status);
            }
            return false;
        }
        offset += chunk.size();
        if (chunk.size() < kChunkSize) {
            break;
        }
    }
    return true;
}

bool HttpJsonClient::downloadFile(const QString& remotePath, const QString& localPath,
                                  QString* error)
{
    QFile file(localPath);
    QDir().mkpath(QFileInfo(localPath).absolutePath());
    if (!file.open(QIODevice::WriteOnly)) {
        if (error != nullptr) {
            *error = QStringLiteral("无法写入本地文件: %1").arg(localPath);
        }
        return false;
    }
    qint64 offset = 0;
    while (true) {
        const QString path =
            QStringLiteral("/api/v1/files/download?path=%1&offset=%2&length=%3")
                .arg(encodedPath(remotePath))
                .arg(offset)
                .arg(kChunkSize);
        int status = 0;
        const QByteArray data = get(path, 30000, &status, error);
        if (status != 200) {
            if (error != nullptr && error->isEmpty()) {
                *error = QStringLiteral("下载失败，HTTP %1").arg(status);
            }
            return false;
        }
        if (data.isEmpty()) {
            break;
        }
        file.write(data);
        offset += data.size();
        if (data.size() < kChunkSize) {
            break;
        }
    }
    file.flush();
    return true;
}

} // namespace syncplayer::manager
