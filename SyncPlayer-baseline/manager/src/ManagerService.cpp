#include "ManagerService.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUrl>
#include <QUrlQuery>

#include <cstdio>
#include <functional>
#include <string>


namespace syncplayer::manager {

namespace {

std::string toStd(const QString& text)
{
    return text.toStdString();
}

QJsonObject errorJson(const QString& code)
{
    QJsonObject object;
    object.insert(QStringLiteral("ok"), false);
    object.insert(QStringLiteral("code"), code);
    return object;
}

QString queryValue(const http::HttpRequest& request, const char* key)
{
    const QUrlQuery query(QString::fromStdString(request.query));
    return query.queryItemValue(QString::fromLatin1(key), QUrl::FullyDecoded);
}

} // namespace

ManagerService::ManagerService(ManagerConfig config, QObject* parent)
    : QObject(parent)
    , config_(std::move(config))
    , registry_(QDir(config_.dataDir).filePath(QStringLiteral("clients.json")))
    , shared_(config_.sharedRoot)
    , downloads_(config_.downloadRoot)
{
}

ManagerService::~ManagerService()
{
    stop();
}

bool ManagerService::start(QString* error)
{
    if (started_) {
        return true;
    }
    if (!shared_.ensure(error)) {
        return false;
    }
    if (!downloads_.ensure(error)) {
        return false;
    }
    QDir().mkpath(config_.downloadRoot);
    QDir().mkpath(config_.dataDir);

    http_ = std::make_unique<http::HttpServer>();
    http_->setHandler(
        [this](const http::HttpRequest& request) { return handle(request); });
    const QString bindAddress = config_.bindAddress.trimmed();
    if (!http_->listen(bindAddress.isEmpty() ? QStringLiteral("0.0.0.0") : bindAddress,
                       config_.httpPort)) {
        if (error != nullptr) {
            *error = QStringLiteral("管理端口监听失败: %1 (端口 %2)")
                         .arg(http_->errorText())
                         .arg(config_.httpPort);
        }
        return false;
    }
    httpPort_ = http_->port();
    started_ = true;
    log(QStringLiteral("管理端启动：http=%1 shared=%2")
            .arg(httpPort_)
            .arg(shared_.root()));
    return true;
}

void ManagerService::stop()
{
    if (!started_) {
        return;
    }
    started_ = false;
    http_.reset();
}

QString ManagerService::enqueueCommand(const QString& deviceId, const QString& type,
                                       const QJsonObject& payload, QString* error)
{
    return registry_.enqueue(deviceId, type, payload, error);
}

QString ManagerService::importSharedFile(const QString& sourcePath, QString* error)
{
    return shared_.importFile(sourcePath, error);
}

http::HttpResponse ManagerService::handle(const http::HttpRequest& request)
{
    if (request.path.rfind("/api/v1/", 0) != 0) {
        return http::HttpResponse::json(404, "{\"code\":\"not_found\"}");
    }
    if (!authorized(request)) {
        return http::HttpResponse::json(401, "{\"code\":\"unauthorized\"}");
    }
    return handleApi(request);
}

bool ManagerService::authorized(const http::HttpRequest& request) const
{
    if (config_.token.isEmpty()) {
        return true;
    }
    const auto it = request.headers.find("authorization");
    if (it == request.headers.end()) {
        return false;
    }
    const QString value = QString::fromStdString(it->second).trimmed();
    return value.compare(QStringLiteral("Bearer %1").arg(config_.token),
                         Qt::CaseInsensitive) == 0;
}

http::HttpResponse ManagerService::handleApi(const http::HttpRequest& request)
{
    const std::string& path = request.path;
    const std::string method = request.method;

    if (path == "/api/v1/health" && method == "GET") {
        QJsonObject object;
        object.insert(QStringLiteral("ok"), true);
        object.insert(QStringLiteral("httpPort"), httpPort_);
        object.insert(QStringLiteral("sharedRoot"), shared_.root());
        return http::HttpResponse::json(
            200, QJsonDocument(object).toJson(QJsonDocument::Compact).toStdString());
    }

    if (path == "/api/v1/client/heartbeat" && method == "POST") {
        const QJsonObject body = QJsonDocument::fromJson(
            QByteArray::fromStdString(request.body)).object();
        QString error;
        const QJsonObject response = registry_.handleHeartbeat(body, &error);
        if (!error.isEmpty()) {
            return http::HttpResponse::json(
                400, QJsonDocument(errorJson(error)).toJson(QJsonDocument::Compact)
                         .toStdString());
        }
        return http::HttpResponse::json(
            200, QJsonDocument(response).toJson(QJsonDocument::Compact).toStdString());
    }

    if (path == "/api/v1/client/result" && method == "POST") {
        const QJsonObject body = QJsonDocument::fromJson(
            QByteArray::fromStdString(request.body)).object();
        QString error;
        if (!registry_.handleResult(body, &error)) {
            return http::HttpResponse::json(
                400, QJsonDocument(errorJson(error)).toJson(QJsonDocument::Compact)
                         .toStdString());
        }
        return http::HttpResponse::json(200, "{\"ok\":true}");
    }

    if (path == "/api/v1/clients" && method == "GET") {
        return http::HttpResponse::json(
            200, QJsonDocument(registry_.snapshot()).toJson(QJsonDocument::Compact)
                     .toStdString());
    }

    const std::string commandPrefix = "/api/v1/clients/";
    if (path.rfind(commandPrefix, 0) == 0 && method == "POST") {
        const std::string rest = path.substr(commandPrefix.size());
        const std::string suffix = "/commands";
        if (rest.size() <= suffix.size() ||
            rest.compare(rest.size() - suffix.size(), suffix.size(), suffix) != 0) {
            return http::HttpResponse::json(404, "{\"code\":\"not_found\"}");
        }
        const QString deviceId = QString::fromStdString(
            rest.substr(0, rest.size() - suffix.size()));
        const QJsonObject body = QJsonDocument::fromJson(
            QByteArray::fromStdString(request.body)).object();
        const QString type = body.value(QStringLiteral("type")).toString().trimmed();
        if (type.isEmpty()) {
            return http::HttpResponse::json(400, "{\"code\":\"missing_type\"}");
        }
        QString error;
        const QString commandId = registry_.enqueue(
            deviceId, type, body.value(QStringLiteral("payload")).toObject(), &error);
        if (commandId.isEmpty()) {
            return http::HttpResponse::json(
                400, QJsonDocument(errorJson(error)).toJson(QJsonDocument::Compact)
                         .toStdString());
        }
        QJsonObject response;
        response.insert(QStringLiteral("ok"), true);
        response.insert(QStringLiteral("commandId"), commandId);
        return http::HttpResponse::json(
            200, QJsonDocument(response).toJson(QJsonDocument::Compact).toStdString());
    }

    if (path == "/api/v1/files/list" && method == "GET") {
        return http::HttpResponse::json(
            200, QJsonDocument(shared_.list()).toJson(QJsonDocument::Compact).toStdString());
    }

    if (path == "/api/v1/files/upload" && method == "POST") {
        const QString relative = queryValue(request, "path");
        bool offsetOk = false;
        const qint64 offset =
            queryValue(request, "offset").toLongLong(&offsetOk);
        if (relative.isEmpty() || !offsetOk || offset < 0) {
            return http::HttpResponse::json(400, "{\"code\":\"bad_request\"}");
        }
        QString error;
        const QByteArray data = QByteArray::fromStdString(request.body);
        // 客户端下载回传统一走 downloads/ 前缀，落到 downloadRoot。
        const bool toDownloads = relative.startsWith(QLatin1String("downloads/"));
        const QString target = toDownloads ? relative.mid(10) : relative;
        const bool written = toDownloads
            ? downloads_.writeChunk(target, offset, data, &error)
            : shared_.writeChunk(target, offset, data, &error);
        if (!written) {
            QJsonObject object = errorJson(QStringLiteral("write_failed"));
            object.insert(QStringLiteral("detail"), error);
            return http::HttpResponse::json(
                500, QJsonDocument(object).toJson(QJsonDocument::Compact).toStdString());
        }
        QJsonObject response;
        response.insert(QStringLiteral("ok"), true);
        response.insert(QStringLiteral("received"), data.size());
        response.insert(QStringLiteral("nextOffset"), static_cast<double>(offset + data.size()));
        return http::HttpResponse::json(
            200, QJsonDocument(response).toJson(QJsonDocument::Compact).toStdString());
    }

    if (path == "/api/v1/files/download" && method == "GET") {
        const QString relative = queryValue(request, "path");
        bool offsetOk = false;
        const qint64 offset = queryValue(request, "offset").toLongLong(&offsetOk);
        bool lengthOk = false;
        const int length = queryValue(request, "length").toInt(&lengthOk);
        if (relative.isEmpty() || !offsetOk || !lengthOk) {
            return http::HttpResponse::json(400, "{\"code\":\"bad_request\"}");
        }
        QString error;
        const QByteArray data = shared_.readChunk(relative, offset, length, &error);
        if (data.isEmpty() && !error.isEmpty()) {
            QJsonObject object = errorJson(QStringLiteral("read_failed"));
            object.insert(QStringLiteral("detail"), error);
            return http::HttpResponse::json(
                404, QJsonDocument(object).toJson(QJsonDocument::Compact).toStdString());
        }
        http::HttpResponse response;
        response.status = 200;
        response.contentType = "application/octet-stream";
        response.body = data.toStdString();
        return response;
    }

    if (path == "/api/v1/files" && method == "DELETE") {
        const QString relative = queryValue(request, "path");
        QString error;
        if (!shared_.remove(relative, &error)) {
            return http::HttpResponse::json(400, "{\"code\":\"delete_failed\"}");
        }
        return http::HttpResponse::json(200, "{\"ok\":true}");
    }

    return http::HttpResponse::json(404, "{\"code\":\"not_found\"}");
}

void ManagerService::log(const QString& text)
{
    std::fprintf(stdout, "[manager] %s\n", text.toUtf8().constData());
    std::fflush(stdout);
    emit logMessage(text);
}

} // namespace syncplayer::manager
