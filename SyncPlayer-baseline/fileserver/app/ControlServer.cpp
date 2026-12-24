#include "ControlServer.h"

#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMetaObject>
#include <QString>
#include <QTimer>

#include <utility>

namespace syncplayer::fileserver::app {

ControlServer::ControlServer(fileserver::FileServer& files,
                             transport::FileTransferServer& transfer,
                             QObject* parent)
    : QObject(parent)
    , files_(files)
    , transfer_(transfer)
{
}

bool ControlServer::listen(const QString& pipeName, QString* error)
{
    server_ = new QLocalServer(this);
    QLocalServer::removeServer(pipeName);
    if (!server_->listen(pipeName)) {
        if (error != nullptr) {
            *error = server_->errorString();
        }
        return false;
    }
    connect(server_, &QLocalServer::newConnection, this, &ControlServer::onNewConnection);
    return true;
}

void ControlServer::setFilePort(quint16 port)
{
    filePort_ = port;
}

void ControlServer::sendFrame(const QJsonObject& object)
{
    if (socket_ == nullptr || socket_->state() != QLocalSocket::ConnectedState) {
        return;
    }
    socket_->write(control::frame(object));
    socket_->flush();
}

QJsonObject ControlServer::snapshot() const
{
    QJsonObject object;
    object.insert(QStringLiteral("filePort"), static_cast<int>(filePort_));
    object.insert(QStringLiteral("revision"), static_cast<double>(files_.revision()));
    object.insert(QStringLiteral("lightingRevision"),
                  static_cast<double>(files_.lightingRevision()));
    object.insert(QStringLiteral("materials"), control::toJson(files_.materials()));
    object.insert(QStringLiteral("lightingMaterials"),
                  control::toJson(files_.lightingMaterials()));
    return object;
}

bool ControlServer::sendMessage(protocol::RoomId roomId, protocol::Role role,
                                protocol::Guid sessionId,
                                const protocol::Message& message)
{
    const QString frame = control::messageToHex(message);
    if (frame.isEmpty()) {
        return false;
    }
    // 进房前（roomId==0）的同步回程直接回到发起连接，不依赖服务端会话。
    if (roomId == 0 && !protocol::isNullGuid(sessionId)) {
        const auto found = sessionConnections_.find(protocol::guidToHex(sessionId));
        if (found != sessionConnections_.end()) {
            return transfer_.sendToConnection(found->second, message);
        }
    }
    QJsonObject object;
    object.insert(QStringLiteral("type"), QStringLiteral("send"));
    object.insert(QStringLiteral("roomId"), static_cast<double>(roomId));
    object.insert(QStringLiteral("role"), static_cast<int>(role));
    object.insert(QStringLiteral("sessionId"),
                  QString::fromStdString(protocol::guidToHex(sessionId)));
    object.insert(QStringLiteral("frame"), frame);
    sendFrame(object);
    return true;
}

void ControlServer::broadcastMessage(const protocol::Message& message)
{
    const QString frame = control::messageToHex(message);
    if (frame.isEmpty()) {
        return;
    }
    QJsonObject object;
    object.insert(QStringLiteral("type"), QStringLiteral("broadcast"));
    object.insert(QStringLiteral("frame"), frame);
    sendFrame(object);
}

bool ControlServer::canRefresh(std::string& reason)
{
    if (socket_ == nullptr || socket_->state() != QLocalSocket::ConnectedState) {
        reason = "fileserver 未连接服务端";
        return false;
    }
    const quint64 requestId = nextRequestId_++;
    QJsonObject object;
    object.insert(QStringLiteral("type"), QStringLiteral("canRefresh"));
    object.insert(QStringLiteral("requestId"), static_cast<double>(requestId));
    refreshWaiting_ = true;
    refreshAllowed_ = false;
    refreshReason_.clear();
    refreshRequestId_ = requestId;
    sendFrame(object);

    QEventLoop loop;
    refreshLoop_ = &loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(1500);
    loop.exec();
    refreshLoop_ = nullptr;
    refreshWaiting_ = false;

    if (refreshRequestId_ != requestId) {
        reason = "fileserver 等待服务端回执超时";
        return false;
    }
    reason = refreshReason_;
    return refreshAllowed_;
}

void ControlServer::post(std::function<void()> task)
{
    QMetaObject::invokeMethod(this, std::move(task), Qt::QueuedConnection);
}

void ControlServer::onNewConnection()
{
    while (server_ != nullptr && server_->hasPendingConnections()) {
        QLocalSocket* socket = server_->nextPendingConnection();
        if (socket_ != nullptr) {
            socket_->disconnect(this);
            socket_->deleteLater();
        }
        socket_ = socket;
        connect(socket_, &QLocalSocket::readyRead, this, &ControlServer::onReadyRead);
        connect(socket_, &QLocalSocket::disconnected, this,
                &ControlServer::onSocketDisconnected);
        QJsonObject hello;
        hello.insert(QStringLiteral("type"), QStringLiteral("hello"));
        const QJsonObject state = snapshot();
        for (auto it = state.begin(); it != state.end(); ++it) {
            hello.insert(it.key(), it.value());
        }
        sendFrame(hello);
    }
}

void ControlServer::onReadyRead()
{
    if (socket_ == nullptr) {
        return;
    }
    reader_.append(socket_->readAll());
    QJsonObject object;
    while (reader_.next(object)) {
        handleObject(object);
    }
}

void ControlServer::onSocketDisconnected()
{
    if (socket_ != nullptr) {
        socket_->deleteLater();
        socket_ = nullptr;
    }
    reader_.clear();
}

void ControlServer::handleObject(const QJsonObject& object)
{
    const QString type = object.value(QStringLiteral("type")).toString();
    if (type == QLatin1String("message")) {
        protocol::Message message;
        const QString frame = object.value(QStringLiteral("frame")).toString();
        if (!control::messageFromHex(frame, message)) {
            return;
        }
        const protocol::RoomId roomId = static_cast<protocol::RoomId>(
            object.value(QStringLiteral("roomId")).toDouble());
        const auto role = static_cast<protocol::Role>(
            object.value(QStringLiteral("role")).toInt());
        protocol::Guid sessionId{};
        (void)protocol::guidFromHex(
            object.value(QStringLiteral("sessionId")).toString().toStdString(), sessionId);
        const quint64 connectionId = static_cast<quint64>(
            object.value(QStringLiteral("connectionId")).toDouble());
        // 仅文件连接直连消息携带 connectionId；服务端转发的消息不覆盖已有映射。
        if (connectionId != 0 && !protocol::isNullGuid(sessionId)) {
            sessionConnections_[protocol::guidToHex(sessionId)] = connectionId;
        }
        if (std::get_if<protocol::MaterialSelect>(&message) != nullptr) {
            const auto* select = std::get_if<protocol::MaterialSelect>(&message);
            QJsonObject event;
            event.insert(QStringLiteral("type"), QStringLiteral("materialSelect"));
            event.insert(QStringLiteral("roomId"), static_cast<double>(roomId));
            event.insert(QStringLiteral("role"), static_cast<int>(role));
            event.insert(QStringLiteral("sessionId"),
                         QString::fromStdString(protocol::guidToHex(sessionId)));
            event.insert(QStringLiteral("materialHash"),
                         QString::fromStdString(select->materialHash));
            event.insert(QStringLiteral("playlistIndex"),
                         static_cast<double>(select->playlistIndex));
            sendFrame(event);
            return;
        }
        (void)files_.handleMessage(roomId, role, sessionId, message);
        return;
    }
    if (type == QLatin1String("request")) {
        handleRequest(object);
        return;
    }
    if (type == QLatin1String("canRefreshResult")) {
        const quint64 requestId = static_cast<quint64>(
            object.value(QStringLiteral("requestId")).toDouble());
        if (!refreshWaiting_ || requestId != refreshRequestId_) {
            return;
        }
        refreshAllowed_ = object.value(QStringLiteral("allowed")).toBool();
        refreshReason_ =
            object.value(QStringLiteral("reason")).toString().toStdString();
        if (refreshLoop_ != nullptr) {
            static_cast<QEventLoop*>(refreshLoop_)->quit();
        }
    }
}

void ControlServer::handleRequest(const QJsonObject& object)
{
    const quint64 requestId = static_cast<quint64>(
        object.value(QStringLiteral("requestId")).toDouble());
    const QString op = object.value(QStringLiteral("op")).toString();
    std::string error;
    bool ok = false;
    QJsonObject extra;
    if (op == QLatin1String("rescan")) {
        ok = files_.rescan(error);
        if (ok) {
            (void)files_.rescanLighting(error);
        }
    } else if (op == QLatin1String("rescanLighting")) {
        ok = files_.rescanLighting(error);
    } else if (op == QLatin1String("deleteMaterial")) {
        ok = files_.deleteMaterial(
            object.value(QStringLiteral("sha256")).toString().toStdString(), error);
    } else if (op == QLatin1String("deleteEntry")) {
        ok = files_.deleteEntry(
            object.value(QStringLiteral("materialId")).toString().toStdString(), error);
    } else if (op == QLatin1String("deleteLightingEntry")) {
        ok = files_.deleteLightingEntry(
            object.value(QStringLiteral("entryId")).toString().toStdString(), error);
    } else if (op == QLatin1String("syncFromFolder")) {
        ok = files_.syncFromFolder(error);
    } else if (op == QLatin1String("syncLightingFromFolder")) {
        ok = files_.syncLightingFromFolder(error);
    } else if (op == QLatin1String("importMaterialFile")) {
        fileserver::MaterialEntry entry;
        entry.materialId =
            object.value(QStringLiteral("materialId")).toString().toStdString();
        const QByteArray nativePath = QFile::encodeName(
            object.value(QStringLiteral("nativePath")).toString());
        ok = files_.importMaterialFile(nativePath.toStdString(), entry.materialId,
                                       entry, error);
        if (ok) {
            extra.insert(QStringLiteral("entry"), control::toJson(entry));
        }
    } else if (op == QLatin1String("commitMaterials")) {
        std::vector<fileserver::MaterialEntry> entries = control::materialsFromJson(
            object.value(QStringLiteral("entries")).toArray());
        ok = files_.commitMaterials(std::move(entries), error);
    } else if (op == QLatin1String("snapshot")) {
        ok = true;
    } else {
        error = "unknown op";
    }

    QJsonObject response;
    response.insert(QStringLiteral("type"), QStringLiteral("response"));
    response.insert(QStringLiteral("requestId"), static_cast<double>(requestId));
    response.insert(QStringLiteral("ok"), ok);
    response.insert(QStringLiteral("error"), QString::fromStdString(error));
    const QJsonObject state = snapshot();
    for (auto it = state.begin(); it != state.end(); ++it) {
        response.insert(it.key(), it.value());
    }
    for (auto it = extra.begin(); it != extra.end(); ++it) {
        response.insert(it.key(), it.value());
    }
    sendFrame(response);
}

void ControlServer::onFileMessage(quint64 connectionId, protocol::RoomId roomId,
                                  protocol::Role role, protocol::Guid sessionId,
                                  protocol::Message message)
{
    if (!protocol::isNullGuid(sessionId)) {
        sessionConnections_[protocol::guidToHex(sessionId)] = connectionId;
    }
    if (const auto* select = std::get_if<protocol::MaterialSelect>(&message)) {
        QJsonObject event;
        event.insert(QStringLiteral("type"), QStringLiteral("materialSelect"));
        event.insert(QStringLiteral("roomId"), static_cast<double>(roomId));
        event.insert(QStringLiteral("role"), static_cast<int>(role));
        event.insert(QStringLiteral("sessionId"),
                     QString::fromStdString(protocol::guidToHex(sessionId)));
        event.insert(QStringLiteral("materialHash"),
                     QString::fromStdString(select->materialHash));
        event.insert(QStringLiteral("playlistIndex"),
                     static_cast<double>(select->playlistIndex));
        sendFrame(event);
        return;
    }
    (void)files_.handleMessage(roomId, role, sessionId, std::move(message));
}

void ControlServer::onFileClosed(quint64 connectionId, protocol::RoomId roomId,
                                 protocol::Role role, protocol::Guid sessionId)
{
    (void)connectionId;
    if (!protocol::isNullGuid(sessionId)) {
        sessionConnections_.erase(protocol::guidToHex(sessionId));
    }
    if (roomId == 0 || protocol::isNullGuid(sessionId)) {
        return;
    }
    files_.onSessionClosed(roomId, sessionId);
    QJsonObject event;
    event.insert(QStringLiteral("type"), QStringLiteral("sessionClosed"));
    event.insert(QStringLiteral("roomId"), static_cast<double>(roomId));
    event.insert(QStringLiteral("role"), static_cast<int>(role));
    event.insert(QStringLiteral("sessionId"),
                 QString::fromStdString(protocol::guidToHex(sessionId)));
    sendFrame(event);
}

} // namespace syncplayer::fileserver::app
