#include <algorithm>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QSharedPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>

#include "SharePanel/File/FileTransferService.h"
#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

using namespace sc;
using namespace sc::sdk;
using namespace sc::filetransfer;

QString envString(const char* name, const QString& fallback) {
    const QByteArray value = qgetenv(name);
    return value.isEmpty() ? fallback : QString::fromUtf8(value);
}

quint16 envPort(const char* name, quint16 fallback) {
    bool ok = false;
    const quint16 value = static_cast<quint16>(envString(name, QString::number(fallback)).toUInt(&ok));
    return ok && value != 0 ? value : fallback;
}

QString sanitizeRelativePath(const QString& input) {
    QString value = input.trimmed();
    value.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (value.isEmpty() || value.startsWith(QLatin1Char('/')) || value.contains(QLatin1Char(':'))) {
        return {};
    }
    const QStringList parts = value.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString& part : parts) {
        if (part == QLatin1String(".") || part == QLatin1String("..")) {
            return {};
        }
    }
    return value;
}

QString hostFileName(const QString& path) {
    const QString value = path.trimmed();
    const int slash = std::max(value.lastIndexOf(QLatin1Char('/')),
                               value.lastIndexOf(QLatin1Char('\\')));
    return slash >= 0 ? value.mid(slash + 1) : value;
}

struct TransferTask {
    QString id;
    QString direction;
    QString targetGuid;
    QString targetName;
    QString remotePath;
    QString localPath;
    QString tempPath;
    QString status = QStringLiteral("queued");
    QString error;
    qint64 total = 0;
    qint64 transferred = 0;
    double speedBps = 0.0;
    qint64 createdMs = 0;
    qint64 startedMs = 0;
    qint64 finishedMs = 0;
};

struct HttpConnection {
    explicit HttpConnection(QTcpSocket* s) : socket(s) {}

    QTcpSocket* socket = nullptr;
    QByteArray buffer;
    QByteArray requestBody;
    QString method;
    QString target;
    QHash<QString, QString> headers;
    bool headersParsed = false;
    bool finished = false;
    qint64 contentLength = 0;
    QString uploadTaskId;
    QSharedPointer<QFile> uploadFile;
    qint64 uploadRemaining = 0;
    QSharedPointer<QFile> downloadFile;
};

using ConnectionPtr = QSharedPointer<HttpConnection>;

class TransferWebGateway final : public QTcpServer {
public:
    void configure(GroupAdminHandle admin,
                   std::shared_ptr<FileTransferService> fileService,
                   const QString& groupAccount,
                   const QString& gatewayGuid,
                   const QString& demoPeerGuid,
                   const QString& incomingDirectory,
                   const QString& htmlPath) {
        admin_ = std::move(admin);
        fileService_ = std::move(fileService);
        groupAccount_ = groupAccount;
        gatewayGuid_ = gatewayGuid;
        demoPeerGuid_ = demoPeerGuid;
        incomingDirectory_ = incomingDirectory;
        htmlPath_ = htmlPath;
    }

    FileTransferEventHandler eventHandler() {
        return [this](const FileTransferEvent& event) { updateTaskFromEvent(event); };
    }

    void updateTaskFromEvent(const FileTransferEvent& event) {
        const QString id = QString::fromStdString(event.transferId);
        std::shared_ptr<TransferTask> task;
        QString finishedTempPath;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = tasks_.find(id);
            if (it == tasks_.end()) {
                return;
            }
            task = it->second;
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            switch (event.type) {
            case EventType::Started:
                task->status = QStringLiteral("transferring");
                task->total = static_cast<qint64>(event.totalSize);
                if (task->startedMs == 0) {
                    task->startedMs = now;
                }
                break;
            case EventType::Progress:
                task->status = QStringLiteral("transferring");
                task->total = static_cast<qint64>(event.totalSize);
                task->transferred = static_cast<qint64>(event.transferredBytes);
                task->speedBps = calculateSpeed(*task, now);
                break;
            case EventType::Completed:
                task->status = QStringLiteral("completed");
                task->total = static_cast<qint64>(event.totalSize);
                task->transferred = task->total;
                task->finishedMs = now;
                task->speedBps = calculateSpeed(*task, now);
                if (task->direction == QLatin1String("push") &&
                    !task->tempPath.isEmpty()) {
                    finishedTempPath = task->tempPath;
                    task->tempPath.clear();
                }
                break;
            case EventType::Failed:
            case EventType::Cancelled:
                task->status = event.type == EventType::Cancelled
                                   ? QStringLiteral("cancelled")
                                   : QStringLiteral("failed");
                task->error = QString::fromStdString(
                    std::string(errorCodeName(event.error)) + ": " + event.message);
                task->finishedMs = now;
                if (task->direction == QLatin1String("push") &&
                    !task->tempPath.isEmpty()) {
                    finishedTempPath = task->tempPath;
                    task->tempPath.clear();
                }
                break;
            }
        }
        if (!finishedTempPath.isEmpty()) {
            QFile::remove(finishedTempPath);
        }
    }

    QString beginPush(const QString& targetGuid,
                      const QString& remotePath,
                      qint64 size,
                      QString* error) {
        if (!isTargetKnown(targetGuid)) {
            *error = QStringLiteral("目标客户端不在线或不属于当前分组");
            return {};
        }
        const QString id = makeId();
        const QString tempPath = QDir(tempDirectory()).filePath(id + QStringLiteral(".upload"));
        auto task = std::make_shared<TransferTask>();
        task->id = id;
        task->direction = QStringLiteral("push");
        task->targetGuid = targetGuid;
        task->remotePath = remotePath;
        task->status = QStringLiteral("uploading");
        task->total = size;
        task->tempPath = tempPath;
        task->createdMs = QDateTime::currentMSecsSinceEpoch();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tasks_[id] = task;
        }
        return id;
    }

    QString finishPush(const QString& taskId) {
        std::shared_ptr<TransferTask> task;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = tasks_.find(taskId);
            if (it == tasks_.end()) {
                return {};
            }
            task = it->second;
        }
        std::string transferId;
        const auto result = fileService_->pushFile(
            task->targetGuid.toStdString(),
            task->tempPath.toStdString(),
            task->remotePath.toStdString(),
            &transferId);
        if (!result.ok()) {
            updateExplicitFailure(taskId,
                                  QString::fromStdString(result.message));
            return taskId;
        }
        const QString protocolId = QString::fromStdString(transferId);
        std::lock_guard<std::mutex> lock(mutex_);
        tasks_.erase(taskId);
        task->id = protocolId;
        tasks_[protocolId] = task;
        return protocolId;
    }

    QString startPull(const QString& targetGuid,
                      const QString& sourcePath,
                      const QString& localName,
                      QString* error) {
        if (!isTargetKnown(targetGuid)) {
            *error = QStringLiteral("目标客户端不在线或不属于当前分组");
            return {};
        }
        const QString destination = QDir(incomingDirectory_).filePath(localName);
        if (!QDir().mkpath(QFileInfo(destination).absolutePath())) {
            *error = QStringLiteral("无法创建本地接收目录");
            return {};
        }
        std::string transferId;
        const auto result = fileService_->pullFile(
            targetGuid.toStdString(),
            sourcePath.toStdString(),
            destination.toStdString(),
            &transferId);
        if (!result.ok()) {
            *error = QString::fromStdString(result.message);
            return {};
        }
        auto task = std::make_shared<TransferTask>();
        task->id = QString::fromStdString(transferId);
        task->direction = QStringLiteral("pull");
        task->targetGuid = targetGuid;
        task->remotePath = sourcePath;
        task->localPath = destination;
        task->createdMs = QDateTime::currentMSecsSinceEpoch();
        task->startedMs = task->createdMs;
        std::lock_guard<std::mutex> lock(mutex_);
        tasks_[task->id] = task;
        return task->id;
    }

    void cancelTask(const QString& id) {
        std::shared_ptr<TransferTask> task;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = tasks_.find(id);
            if (it == tasks_.end()) {
                return;
            }
            task = it->second;
        }
        fileService_->cancel(id.toStdString(), QStringLiteral("cancelled from web console").toStdString());
    }

protected:
    void incomingConnection(qintptr socketDescriptor) override {
        auto* socket = new QTcpSocket(this);
        socket->setSocketDescriptor(socketDescriptor);
        ConnectionPtr state(new HttpConnection(socket));
        connections_.insert(socket, state);

        QObject::connect(socket, &QTcpSocket::readyRead, socket,
                         [this, state]() { handleReadyRead(state); });
        QObject::connect(socket, &QTcpSocket::disconnected, socket,
                         [this, socket]() { connections_.remove(socket); socket->deleteLater(); });
    }

private:
    static double calculateSpeed(const TransferTask& task, qint64 now) {
        const qint64 elapsed = task.startedMs > 0 ? now - task.startedMs : 0;
        if (elapsed <= 0) {
            return 0.0;
        }
        return static_cast<double>(task.transferred) * 1000.0 / static_cast<double>(elapsed);
    }

    static QString makeId() {
        return QString::fromLatin1(QUuid::createUuid().toRfc4122().toHex());
    }

    static QString tempDirectory() {
        const QString path = QDir(QDir::tempPath()).filePath(QStringLiteral("sharepanel-web-uploads"));
        QDir().mkpath(path);
        return path;
    }

    void updateExplicitFailure(const QString& id, const QString& message) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = tasks_.find(id);
        if (it == tasks_.end()) {
            return;
        }
        it->second->status = QStringLiteral("failed");
        it->second->error = message;
        it->second->finishedMs = QDateTime::currentMSecsSinceEpoch();
    }

    bool isTargetKnown(const QString& targetGuid) {
        if (!admin_) {
            return false;
        }
        std::vector<GroupPeerInfo> peers;
        if (!admin_.listClients(groupAccount_.toStdString(), &peers).ok()) {
            return false;
        }
        return std::any_of(peers.begin(), peers.end(),
                           [&](const GroupPeerInfo& peer) {
                               return QString::fromStdString(peer.guid) == targetGuid &&
                                      peer.online;
                           });
    }

    void handleReadyRead(const ConnectionPtr& state) {
        if (state->finished) {
            return;
        }
        state->buffer += state->socket->readAll();
        if (!state->headersParsed) {
            parseHeaders(state);
            if (state->finished) {
                return;
            }
        }

        if (state->uploadFile) {
            consumeUploadBody(state);
            return;
        }

        if (state->contentLength > 0) {
            if (static_cast<qint64>(state->buffer.size()) < state->contentLength) {
                return;
            }
            state->requestBody = state->buffer.left(static_cast<qsizetype>(state->contentLength));
            state->buffer.remove(0, static_cast<qsizetype>(state->contentLength));
        }
        handleRequest(state);
    }

    void parseHeaders(const ConnectionPtr& state) {
        const int end = state->buffer.indexOf("\r\n\r\n");
        if (end < 0) {
            return;
        }
        const QByteArray headerBytes = state->buffer.left(end);
        state->buffer.remove(0, end + 4);
        QList<QByteArray> lines = headerBytes.split('\n');
        for (QByteArray& line : lines) {
            if (line.endsWith('\r')) {
                line.chop(1);
            }
        }
        if (lines.isEmpty()) {
            sendError(state, 400, QStringLiteral("empty request"));
            return;
        }
        const QList<QByteArray> requestParts = lines.first().split(' ');
        if (requestParts.size() < 2) {
            sendError(state, 400, QStringLiteral("invalid request line"));
            return;
        }
        state->method = QString::fromLatin1(requestParts[0]);
        state->target = QString::fromLatin1(requestParts[1]);
        for (int i = 1; i < lines.size(); ++i) {
            const int colon = lines[i].indexOf(':');
            if (colon <= 0) {
                continue;
            }
            const QString key = QString::fromLatin1(lines[i].left(colon)).trimmed().toLower();
            const QString value = QString::fromLatin1(lines[i].mid(colon + 1)).trimmed();
            state->headers.insert(key, value);
        }
        state->contentLength = state->headers.value(QStringLiteral("content-length")).toLongLong();
        state->headersParsed = true;

        const QUrl url(state->target);
        const QUrlQuery query(url);
        if (state->method == QLatin1String("POST") &&
            url.path() == QLatin1String("/api/push")) {
            preparePushUpload(state, query);
        }
    }

    void preparePushUpload(const ConnectionPtr& state, const QUrlQuery& query) {
        const QString targetGuid = query.queryItemValue(QStringLiteral("targetGuid"));
        const QString remotePath =
            sanitizeRelativePath(query.queryItemValue(QStringLiteral("remotePath")));
        if (targetGuid.isEmpty() || remotePath.isEmpty() || state->contentLength <= 0) {
            sendError(state, 400,
                      QStringLiteral("targetGuid, safe remotePath and Content-Length are required"));
            return;
        }
        QString error;
        const QString id = beginPush(targetGuid, remotePath, state->contentLength, &error);
        if (id.isEmpty()) {
            sendError(state, 403, error);
            return;
        }
        auto file = QSharedPointer<QFile>(new QFile(QDir(tempDirectory()).filePath(id + QStringLiteral(".upload"))));
        if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            updateExplicitFailure(id, QStringLiteral("cannot create upload temporary file"));
            sendError(state, 500, QStringLiteral("cannot create upload temporary file"));
            return;
        }
        state->uploadTaskId = id;
        state->uploadFile = file;
        state->uploadRemaining = state->contentLength;
    }

    void consumeUploadBody(const ConnectionPtr& state) {
        while (state->uploadRemaining > 0 && !state->buffer.isEmpty()) {
            const qsizetype take = static_cast<qsizetype>(
                std::min<qint64>(state->uploadRemaining, state->buffer.size()));
            const QByteArray chunk = state->buffer.left(take);
            state->buffer.remove(0, take);
            if (state->uploadFile->write(chunk) != take) {
                state->uploadFile->close();
                updateExplicitFailure(state->uploadTaskId,
                                      QStringLiteral("write upload temporary file failed"));
                sendError(state, 500, QStringLiteral("write upload temporary file failed"));
                return;
            }
            state->uploadRemaining -= take;
        }
        if (state->uploadRemaining == 0) {
            state->uploadFile->close();
            const QString finalTaskId = finishPush(state->uploadTaskId);
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("taskId"), finalTaskId}});
        }
    }

    void handleRequest(const ConnectionPtr& state) {
        const QUrl url(state->target);
        const QString path = url.path();
        const QUrlQuery query(url);

        if (state->method == QLatin1String("GET") &&
            (path == QLatin1String("/") || path == QLatin1String("/index.html"))) {
            sendHtmlPage(state);
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/config")) {
            sendJson(state, configJson());
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/clients")) {
            sendJson(state, clientsJson());
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/tasks")) {
            sendJson(state, tasksJson(query.queryItemValue(QStringLiteral("id"))));
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/files")) {
            sendJson(state, filesJson());
            return;
        }
        if (state->method == QLatin1String("GET") &&
            (path == QLatin1String("/api/download") || path == QLatin1String("/api/file"))) {
            serveDownload(state, query);
            return;
        }
        if (state->method == QLatin1String("POST") && path == QLatin1String("/api/cancel")) {
            const QString id = query.queryItemValue(QStringLiteral("id"));
            cancelTask(id);
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true}});
            return;
        }
        if (state->method == QLatin1String("POST") && path == QLatin1String("/api/pull")) {
            handlePullRequest(state);
            return;
        }
        sendError(state, 404, QStringLiteral("not found"));
    }

    void handlePullRequest(const ConnectionPtr& state) {
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(state->requestBody, &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            sendError(state, 400, QStringLiteral("invalid JSON body"));
            return;
        }
        const QJsonObject body = document.object();
        const QString targetGuid = body.value(QStringLiteral("targetGuid")).toString();
        const QString sourcePath =
            sanitizeRelativePath(body.value(QStringLiteral("sourcePath")).toString());
        const QString localName =
            sanitizeRelativePath(body.value(QStringLiteral("localName")).toString());
        if (targetGuid.isEmpty() || sourcePath.isEmpty() || localName.isEmpty()) {
            sendError(state, 400,
                      QStringLiteral("targetGuid, safe sourcePath and localName are required"));
            return;
        }
        QString error;
        const QString id = startPull(targetGuid, sourcePath, localName, &error);
        if (id.isEmpty()) {
            sendError(state, 400, error);
            return;
        }
        sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                    {QStringLiteral("taskId"), id}});
    }

    QJsonObject configJson() const {
        return QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("groupAccount"), groupAccount_},
            {QStringLiteral("gatewayGuid"), gatewayGuid_},
            {QStringLiteral("demoPeerGuid"), demoPeerGuid_},
            {QStringLiteral("incomingDirectory"), QDir(incomingDirectory_).absolutePath()},
            {QStringLiteral("pushPathHint"), QStringLiteral("目标客户端 incomingDirectory 下的相对路径")},
            {QStringLiteral("pullPathHint"), QStringLiteral("目标客户端 outgoingRoot 下的相对路径")}
        };
    }

    QJsonObject clientsJson() {
        QJsonArray clients;
        if (admin_) {
            std::vector<GroupPeerInfo> peers;
            if (admin_.listClients(groupAccount_.toStdString(), &peers).ok()) {
                for (const auto& peer : peers) {
                    const QString guid = QString::fromStdString(peer.guid);
                    QJsonObject item;
                    item.insert(QStringLiteral("guid"), guid);
                    item.insert(QStringLiteral("name"), QString::fromStdString(peer.name));
                    item.insert(QStringLiteral("transport"),
                                QString::fromStdString(groupTransportName(peer.transport)));
                    item.insert(QStringLiteral("online"), peer.online);
                    item.insert(QStringLiteral("address"),
                                QString::fromStdString(peer.transportAddress));
                    item.insert(QStringLiteral("self"), guid == gatewayGuid_);
                    clients.append(item);
                }
            }
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("clients"), clients}};
    }

    QJsonObject tasksJson(const QString& idFilter) const {
        QJsonArray tasks;
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& item : tasks_) {
            const auto& task = *item.second;
            if (!idFilter.isEmpty() && task.id != idFilter) {
                continue;
            }
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            const qint64 elapsed = task.finishedMs > 0
                                       ? task.finishedMs - task.startedMs
                                       : (task.startedMs > 0 ? now - task.startedMs : 0);
            QJsonObject entry;
            entry.insert(QStringLiteral("id"), task.id);
            entry.insert(QStringLiteral("direction"), task.direction);
            entry.insert(QStringLiteral("targetGuid"), task.targetGuid);
            entry.insert(QStringLiteral("remotePath"), task.remotePath);
            entry.insert(QStringLiteral("localPath"), task.localPath);
            entry.insert(QStringLiteral("status"), task.status);
            entry.insert(QStringLiteral("total"), task.total);
            entry.insert(QStringLiteral("transferred"), task.transferred);
            entry.insert(QStringLiteral("speedBps"), task.speedBps);
            entry.insert(QStringLiteral("elapsedMs"), std::max<qint64>(0, elapsed));
            entry.insert(QStringLiteral("error"), task.error);
            entry.insert(QStringLiteral("downloadable"),
                         task.direction == QLatin1String("pull") &&
                             task.status == QLatin1String("completed"));
            tasks.append(entry);
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("tasks"), tasks}};
    }

    QJsonObject filesJson() const {
        QJsonArray files;
        const QString root = QDir(incomingDirectory_).absolutePath();
        QDirIterator iterator(root, QDir::Files, QDirIterator::Subdirectories);
        while (iterator.hasNext()) {
            const QString path = iterator.next();
            if (path.endsWith(QLatin1String(".part"))) {
                continue;
            }
            QFileInfo info(path);
            QJsonObject item;
            item.insert(QStringLiteral("name"), QDir(root).relativeFilePath(path));
            item.insert(QStringLiteral("size"), static_cast<qint64>(info.size()));
            item.insert(QStringLiteral("modifiedMs"), info.lastModified().toMSecsSinceEpoch());
            files.append(item);
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("files"), files}};
    }

    void serveDownload(const ConnectionPtr& state, const QUrlQuery& query) {
        QString path;
        QString name;
        const QString taskId = query.queryItemValue(QStringLiteral("id"));
        if (!taskId.isEmpty()) {
            std::shared_ptr<TransferTask> task;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto it = tasks_.find(taskId);
                if (it != tasks_.end()) {
                    task = it->second;
                }
            }
            if (!task || task->direction != QLatin1String("pull") ||
                task->status != QLatin1String("completed")) {
                sendError(state, 404, QStringLiteral("download task is not completed"));
                return;
            }
            path = task->localPath;
            name = hostFileName(task->remotePath);
        } else {
            name = sanitizeRelativePath(query.queryItemValue(QStringLiteral("name")));
            if (name.isEmpty()) {
                sendError(state, 400, QStringLiteral("id or safe name is required"));
                return;
            }
            path = QDir(incomingDirectory_).filePath(name);
        }

        auto file = QSharedPointer<QFile>(new QFile(path));
        if (!file->open(QIODevice::ReadOnly)) {
            sendError(state, 404, QStringLiteral("file not found"));
            return;
        }
        const QByteArray encodedName = QUrl::toPercentEncoding(name.toUtf8());
        QByteArray header = "HTTP/1.1 200 OK\r\n";
        header += "Content-Type: application/octet-stream\r\n";
        header += "Content-Length: " + QByteArray::number(file->size()) + "\r\n";
        header += "Content-Disposition: attachment; filename*=UTF-8''" + encodedName + "\r\n";
        header += "Connection: close\r\n\r\n";
        state->socket->write(header);
        state->downloadFile = file;
        QTimer::singleShot(0, state->socket, [this, state]() { writeDownloadChunk(state); });
    }

    void writeDownloadChunk(const ConnectionPtr& state) {
        if (!state->downloadFile || state->finished) {
            return;
        }
        if (state->downloadFile->atEnd()) {
            state->downloadFile->close();
            state->downloadFile.clear();
            state->socket->disconnectFromHost();
            return;
        }
        if (state->socket->bytesToWrite() > 512 * 1024) {
            QTimer::singleShot(5, state->socket, [this, state]() { writeDownloadChunk(state); });
            return;
        }
        state->socket->write(state->downloadFile->read(64 * 1024));
        QTimer::singleShot(0, state->socket, [this, state]() { writeDownloadChunk(state); });
    }

    void sendHtmlPage(const ConnectionPtr& state) const {
        QFile file(htmlPath_);
        QByteArray html;
        if (!file.open(QIODevice::ReadOnly) ||
            (html = file.readAll()).isEmpty()) {
            html = "<!doctype html><meta charset=\"utf-8\"><title>SharePanel</title>"
                   "<h1>Web console page not found</h1>"
                   "<p>Expected file: " + htmlPath_.toUtf8() + "</p>";
        }
        sendBytes(state, 200, QStringLiteral("text/html; charset=utf-8"), html);
    }

    void sendJson(const ConnectionPtr& state, const QJsonObject& object,
                  int status = 200) const {
        const QByteArray body = QJsonDocument(object).toJson(QJsonDocument::Compact);
        sendBytes(state, status, QStringLiteral("application/json; charset=utf-8"), body);
    }

    void sendError(const ConnectionPtr& state, int status, const QString& message) const {
        sendJson(state, QJsonObject{{QStringLiteral("ok"), false},
                                    {QStringLiteral("error"), message}}, status);
    }

    void sendBytes(const ConnectionPtr& state, int status,
                   const QString& contentType, const QByteArray& body) const {
        if (state->finished) {
            return;
        }
        QByteArray header = "HTTP/1.1 " + QByteArray::number(status) + " ";
        header += status == 200 ? "OK" : status == 400 ? "Bad Request"
                  : status == 403 ? "Forbidden" : status == 404 ? "Not Found"
                                                                  : "Internal Server Error";
        header += "\r\nContent-Type: " + contentType.toUtf8() + "\r\n";
        header += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
        header += "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
        state->socket->write(header + body);
        state->socket->flush();
        state->socket->disconnectFromHost();
        state->finished = true;
    }

    GroupAdminHandle admin_;
    std::shared_ptr<FileTransferService> fileService_;
    QString groupAccount_;
    QString gatewayGuid_;
    QString demoPeerGuid_;
    QString incomingDirectory_;
    QString htmlPath_;
    mutable std::mutex mutex_;
    std::map<QString, std::shared_ptr<TransferTask>> tasks_;
    QHash<QTcpSocket*, ConnectionPtr> connections_;
};

bool ensureGroup(GroupAdminHandle* admin,
                 const QString& account,
                 const QString& password,
                 GroupInfo* out) {
    std::vector<GroupInfo> groups;
    if (!admin->listGroups(&groups).ok()) {
        return false;
    }
    for (const auto& group : groups) {
        if (QString::fromStdString(group.account) == account) {
            *out = group;
            return true;
        }
    }
    return admin->createGroup("admin", "admin", account.toStdString(),
                              password.toStdString(), "Web Console Group", 0, out).ok();
}

void writeDemoFile(const QString& directory) {
    QDir().mkpath(directory);
    const QString path = QDir(directory).filePath(QStringLiteral("sample.txt"));
    if (QFileInfo::exists(path)) {
        return;
    }
    QFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        file.write("SharePanel web console sample file\n");
        file.write("This file is served by the demo peer's outgoingRoot.\n");
    }
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    const QString databasePath =
        envString("SHAREPANEL_WEB_DB", QStringLiteral("sharepanel_web_groups.sqlite3"));
    const QString groupAccount =
        envString("SHAREPANEL_WEB_GROUP", QStringLiteral("admin1"));
    const QString groupPassword =
        envString("SHAREPANEL_WEB_GROUP_PASSWORD", QStringLiteral("secret"));
    const QString gatewayGuid =
        envString("SHAREPANEL_WEB_GUID", QStringLiteral("guid-web-console"));
    const QString demoPeerGuid =
        envString("SHAREPANEL_WEB_PEER_GUID", QStringLiteral("guid-web-peer"));
    const QString incomingDirectory = QDir::cleanPath(
        envString("SHAREPANEL_WEB_INCOMING", QStringLiteral("web-incoming")));
    const QString gatewayOutgoing = QDir::cleanPath(
        envString("SHAREPANEL_WEB_OUTGOING", QStringLiteral("web-outgoing")));
    const QString peerIncoming = QDir::cleanPath(
        envString("SHAREPANEL_WEB_PEER_INCOMING", QStringLiteral("web-peer-incoming")));
    const QString peerOutgoing = QDir::cleanPath(
        envString("SHAREPANEL_WEB_PEER_OUTGOING", QStringLiteral("web-peer-outgoing")));
    const quint16 tcpPort = envPort("SHAREPANEL_WEB_TCP_PORT", 19030);
    const quint16 httpPort = envPort("SHAREPANEL_WEB_HTTP_PORT", 19080);
    const QString httpHost = envString("SHAREPANEL_WEB_HOST", QStringLiteral("127.0.0.1"));
    const QString htmlPath = envString(
        "SHAREPANEL_WEB_HTML",
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("file_transfer_console.html")));

    QDir().mkpath(incomingDirectory);
    QDir().mkpath(gatewayOutgoing);
    QDir().mkpath(peerIncoming);
    writeDemoFile(peerOutgoing);

    GroupServerOptions groupOptions;
    groupOptions.enabled = true;
    groupOptions.databasePath = databasePath.toStdString();

    GroupAdminHandle admin;
    auto result = SharePanelSdk::openGroupDatabase(groupOptions, &admin);
    if (!result.ok()) {
        std::cerr << "open group database failed: " << result.message << std::endl;
        return 1;
    }
    GroupInfo group;
    if (!ensureGroup(&admin, groupAccount, groupPassword, &group)) {
        std::cerr << "prepare group failed" << std::endl;
        return 2;
    }

    TcpServerHandle tcpServer;
    TcpServerOptions serverOptions;
    serverOptions.port = tcpPort;
    serverOptions.groupServer = groupOptions;
    result = SharePanelSdk::startTcpServer(serverOptions, &tcpServer);
    if (!result.ok()) {
        std::cerr << "start tcp server failed: " << result.message << std::endl;
        return 3;
    }

    std::function<sdk::Result(const std::string&, const Bytes&)> gatewaySend;
    std::function<sdk::Result(const std::string&, const Bytes&)> peerSend;

    FileTransferOptions gatewayFileOptions;
    gatewayFileOptions.selfGuid = gatewayGuid.toStdString();
    gatewayFileOptions.incomingDirectory = incomingDirectory.toStdString();
    gatewayFileOptions.outgoingRoot = gatewayOutgoing.toStdString();
    gatewayFileOptions.chunkSize = 64 * 1024;

    FileTransferOptions peerFileOptions = gatewayFileOptions;
    peerFileOptions.selfGuid = demoPeerGuid.toStdString();
    peerFileOptions.incomingDirectory = peerIncoming.toStdString();
    peerFileOptions.outgoingRoot = peerOutgoing.toStdString();

    auto gatewayFile = std::make_shared<FileTransferService>(
        gatewayFileOptions,
        [&gatewaySend](const std::string& peer, const Bytes& frame) {
            return gatewaySend(peer, frame);
        });
    auto peerFile = std::make_shared<FileTransferService>(
        peerFileOptions,
        [&peerSend](const std::string& peer, const Bytes& frame) {
            return peerSend(peer, frame);
        });

    TransferWebGateway web;
    web.configure(admin, gatewayFile, groupAccount, gatewayGuid, demoPeerGuid,
                  incomingDirectory, htmlPath);
    gatewayFile->setEventHandler(web.eventHandler());

    TcpClientOptions gatewayOptions;
    gatewayOptions.port = tcpPort;
    gatewayOptions.groupClient.account = groupAccount.toStdString();
    gatewayOptions.groupClient.password = groupPassword.toStdString();
    gatewayOptions.groupClient.guid = gatewayGuid.toStdString();
    gatewayOptions.groupClient.name = "Web Console";
    gatewayOptions.groupClient.dataMessageHandler =
        [gatewayFile](const std::string& sender, const Bytes& wire) {
            std::string error;
            gatewayFile->handleFrame(sender, wire, &error);
        };

    TcpClientOptions peerOptions = gatewayOptions;
    peerOptions.groupClient.guid = demoPeerGuid.toStdString();
    peerOptions.groupClient.name = "Web Demo Peer";
    peerOptions.groupClient.dataMessageHandler =
        [peerFile](const std::string& sender, const Bytes& wire) {
            std::string error;
            peerFile->handleFrame(sender, wire, &error);
        };

    TcpClientHandle gateway;
    TcpClientHandle peer;
    result = SharePanelSdk::connectTcpClient(gatewayOptions, &gateway);
    if (!result.ok()) {
        std::cerr << "connect web gateway failed: " << result.message << std::endl;
        return 4;
    }
    result = SharePanelSdk::connectTcpClient(peerOptions, &peer);
    if (!result.ok()) {
        std::cerr << "connect demo peer failed: " << result.message << std::endl;
        return 5;
    }

    gatewaySend = [&gateway](const std::string&, const Bytes& wire) {
        return gateway.send(wire);
    };
    peerSend = [&peer](const std::string&, const Bytes& wire) {
        return peer.send(wire);
    };

    auto startupTimer = new QTimer(&app);
    qint64 startupElapsed = 0;
    QObject::connect(startupTimer, &QTimer::timeout, [&]() {
        startupElapsed += 20;
        if (!gateway.groupAuthState().authenticated ||
            !peer.groupAuthState().authenticated) {
            if (startupElapsed >= 10000) {
                startupTimer->stop();
                std::cerr << "group authentication timeout" << std::endl;
                app.quit();
            }
            return;
        }
        startupTimer->stop();
        if (!web.listen(QHostAddress(httpHost), httpPort)) {
            std::cerr << "start web gateway failed" << std::endl;
            app.quit();
            return;
        }
        std::cout << "SharePanel file transfer web console" << std::endl;
        std::cout << "open http://" << httpHost.toStdString() << ":" << httpPort
                  << "/" << std::endl;
        std::cout << "tcp group port=" << tcpPort << " group=" << groupAccount.toStdString()
                  << std::endl;
        std::cout << "gateway guid=" << gatewayGuid.toStdString()
                  << " demo peer guid=" << demoPeerGuid.toStdString() << std::endl;
        std::cout << "demo peer outgoing root=" << peerOutgoing.toStdString() << std::endl;
        std::cout << "gateway incoming root=" << incomingDirectory.toStdString() << std::endl;
    });
    startupTimer->start(20);

    return app.exec();
}
