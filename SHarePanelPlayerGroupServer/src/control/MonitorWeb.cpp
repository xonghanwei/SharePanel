#include "control/MonitorWeb.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QSysInfo>
#include <QWebSocket>
#include <QWebSocketServer>

#include <algorithm>
#include <cstdio>

#include "control/ManagementLog.h"
#include "control/PlayerCommandCodec.h"
#include "syncplayer/transport/MonoClock.h"
#include "control/RoomManager.h"
#include "control/RoomManagerRegistry.h"
#include "control/RoomMediaLayout.h"

namespace spgs::control {

namespace {

QByteArray jsonResponse(const QJsonObject& object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

QByteArray jsonArrayResponse(const QJsonArray& array)
{
    return QJsonDocument(array).toJson(QJsonDocument::Compact);
}

} // namespace

MonitorWeb::MonitorWeb(const RoomManagerRegistry& registry,
                       quint16 port,
                       quint16 wsPort,
                       QObject* parent)
    : sc::groupserver::GroupServerWebBase(
          kIdentity, QStringLiteral("SharePanelMonitor"), QHostAddress::Any,
          port, wsPort, 256 * 1024 * 1024, parent),
      registry_(registry)
{
}

MonitorWeb::~MonitorWeb()
{
    stop();
}

void MonitorWeb::onStarted()
{
    std::printf("[player-gs] monitor-web http=%u ws=%u rooms=%zu identity=%s\n",
                static_cast<unsigned>(port()), static_cast<unsigned>(wsPort()),
                registry_.size(), identityName().toUtf8().constData());
    std::fflush(stdout);
}

void MonitorWeb::onStopped()
{
}

QByteArray MonitorWeb::tickMessage()
{
    if (wsPort() == 0) {
        return {};
    }
    return jsonResponse(
        {{QStringLiteral("kind"), QStringLiteral("monitor.tick")},
         {QStringLiteral("identity"), identityName()},
         {QStringLiteral("rooms"), QJsonDocument::fromJson(roomsJson()).array()},
         {QStringLiteral("players"), QJsonDocument::fromJson(playersJson()).array()},
         {QStringLiteral("frames"), QJsonDocument::fromJson(
              registry_.rooms().empty()
                  ? QByteArray("[]")
                  : registry_.rooms().front()->frameRelay().toJson()).array()},
         {QStringLiteral("dispatchProgress"),
          QJsonDocument::fromJson(dispatchProgressJson()).array()}});
}

sc::groupserver::GroupServerHttpResponse MonitorWeb::handleRequest(
    const sc::groupserver::GroupServerHttpRequest& request)
{
    using Response = sc::groupserver::GroupServerHttpResponse;
    QByteArray contentType = "application/json; charset=utf-8";
    QByteArray responseBody;
    Response response;
    // 日志统一由日志服务器 19630 查询，本服务器不提供 /api/logs。
    if (request.path == QStringLiteral("/api/logs")) {
        response.status = 404;
        response.contentType = "text/plain; charset=utf-8";
        response.body = "Not Found";
        return response;
    }
    if (request.method == "GET" &&
        request.path == QStringLiteral("/api/stream")) {
        response.status = 200;
        response.body = handleStream(request.query, request.rangeHeader,
                                     &response.status, &contentType,
                                     &response.extraHeaders);
        response.contentType = contentType;
        return response;
    }
    if (request.method == "GET") {
        responseBody = handleGet(request.path, request.query, &contentType);
    } else if (request.method == "POST") {
        responseBody = handlePost(request.path, request.body, request.query);
    } else {
        response.status = 405;
        response.contentType = "application/json; charset=utf-8";
        response.body = "{\"ok\":false,\"error\":\"method not allowed\"}";
        return response;
    }
    if (request.path == QStringLiteral("/api/frame") && responseBody.isEmpty()) {
        response.status = 404;
        contentType = "text/plain";
        responseBody = "no frame";
    }
    response.contentType = contentType;
    response.body = responseBody;
    return response;
}

QByteArray MonitorWeb::handleGet(const QString& path,
                                 const QUrlQuery& query,
                                 QByteArray* contentType)
{
    if (path == QStringLiteral("/") || path == QStringLiteral("/index.html")) {
        *contentType = "text/html; charset=utf-8";
        return renderWall();
    }
    if (path == QStringLiteral("/api/state")) {
        return jsonResponse({{QStringLiteral("ok"), true},
                             {QStringLiteral("displayName"), QStringLiteral("音视频管理服务器")},
                             {QStringLiteral("identity"), QStringLiteral("av-management")},
                             {QStringLiteral("roomCount"),
                              static_cast<int>(registry_.rooms().size())}});
    }
    if (path == QStringLiteral("/api/rooms")) {
        return roomsJson();
    }
    if (path == QStringLiteral("/api/players")) {
        return playersJson();
    }
    if (path == QStringLiteral("/api/playback-state")) {
        return playbackStateJson(query);
    }
    if (path == QStringLiteral("/api/frames")) {
        return registry_.rooms().empty()
            ? QByteArray("[]")
            : registry_.rooms().front()->frameRelay().toJson();
    }
    if (path == QStringLiteral("/api/frame")) {
        const std::string guid =
            query.queryItemValue(QStringLiteral("guid")).toStdString();
        const bool groupOk = query.hasQueryItem(QStringLiteral("groupId"));
        const std::uint32_t groupId =
            query.queryItemValue(QStringLiteral("groupId")).toUInt();
        for (const auto& room : registry_.rooms()) {
            if (groupOk && room->groupId() != groupId) {
                continue;
            }
            const QByteArray frame = room->frameRelay().latestFrame(guid);
            if (!frame.isEmpty()) {
                *contentType = "image/jpeg";
                return frame;
            }
        }
        return {};
    }
    if (path == QStringLiteral("/api/files")) {
        return filesJson(query);
    }
    if (path == QStringLiteral("/api/fileserver-state")) {
        // Same host as the FileServer: derive its deterministic SDK GUID and
        // room store root so players can pull room materials directly.
        const QString seed = QSysInfo::machineHostName() + QLatin1Char('|');
        const QString guid =
            QStringLiteral("guid-fileserver-") +
            QString::fromLatin1(QCryptographicHash::hash(
                seed.toUtf8(), QCryptographicHash::Md5).toHex());
        const auto& roomsList = registry_.rooms();
        const QString storeDir = roomsList.empty()
            ? QString()
            : QFileInfo(roomsList.front()->mediaRoot()).absolutePath();
        const int httpPort = qEnvironmentVariableIntValue(
            "SHAREPANEL_FILESERVER_HTTP_PORT", nullptr);
        const int protoPort = qEnvironmentVariableIntValue(
            "SHAREPANEL_FILESERVER_PROTO_PORT", nullptr);
        return jsonResponse({
            {QStringLiteral("ok"), true},
            {QStringLiteral("sdkGuid"), guid},
            {QStringLiteral("storeDir"), storeDir},
            {QStringLiteral("httpPort"), httpPort > 0 ? httpPort : 19606},
            {QStringLiteral("protoPort"), protoPort > 0 ? protoPort : 19605}});
    }
    if (path == QStringLiteral("/api/dispatch-progress")) {
        return dispatchProgressJson(query.queryItemValue(QStringLiteral("batchId")));
    }
    return jsonResponse({{QStringLiteral("ok"), false},
                         {QStringLiteral("error"), QStringLiteral("unknown endpoint")}});
}

QByteArray MonitorWeb::playbackStateJson(const QUrlQuery& query)
{
    const bool groupOk = query.hasQueryItem(QStringLiteral("groupId"));
    const std::uint32_t groupId =
        query.queryItemValue(QStringLiteral("groupId")).toUInt();
    const std::int64_t nowUs =
        static_cast<std::int64_t>(syncplayer::transport::steadyNowMonoUs());
    for (const auto& room : registry_.rooms()) {
        if (groupOk && room->groupId() != groupId) {
            continue;
        }
        const auto view = room->statusView();
        const auto& members = view.members;
        if (members.empty()) {
            continue;
        }
        const auto it = std::find_if(
            members.begin(), members.end(),
            [&view](const PlayerStatusSnapshot& m) {
                return m.guid == view.primaryGuid;
            });
        const PlayerStatusSnapshot& primary =
            it != members.end() ? *it : members.front();
        QString materialId = QString::fromStdString(primary.materialId).trimmed();
        QString category = QStringLiteral("视频");
        bool streamReady = false;
        if (!materialId.isEmpty()) {
            for (const QString& cat : QStringList{QStringLiteral("音频"),
                                                  QStringLiteral("视频"),
                                                  QStringLiteral("灯光")}) {
                const QString path = resolveMediaPath(
                    room->mediaRoot(), cat, materialId);
                if (!path.isEmpty() && QFileInfo::exists(path)) {
                    category = cat;
                    streamReady = true;
                    break;
                }
            }
        }
        std::int64_t positionUs = primary.positionUs;
        if (primary.playing && primary.startAtHostMonoUs > 0 &&
            nowUs >= primary.startAtHostMonoUs) {
            positionUs = nowUs - primary.startAtHostMonoUs;
        }
        QJsonObject object;
        object.insert(QStringLiteral("ok"), true);
        object.insert(QStringLiteral("groupId"),
                      static_cast<qint64>(room->groupId()));
        object.insert(QStringLiteral("roomId"),
                      static_cast<qint64>(room->roomId()));
        object.insert(QStringLiteral("materialId"), materialId);
        object.insert(QStringLiteral("category"), category);
        object.insert(QStringLiteral("playing"), primary.playing);
        object.insert(QStringLiteral("positionUs"),
                      static_cast<qint64>(positionUs));
        object.insert(QStringLiteral("serverNowUs"),
                      static_cast<qint64>(nowUs));
        object.insert(QStringLiteral("startAtHostMonoUs"),
                      static_cast<qint64>(primary.startAtHostMonoUs));
        object.insert(QStringLiteral("streamReady"), streamReady);
        object.insert(QStringLiteral("playbackId"),
                      static_cast<qint64>(primary.playbackId));
        object.insert(QStringLiteral("primaryGuid"),
                      QString::fromStdString(primary.guid));
        if (streamReady) {
            QString url = QStringLiteral("/api/stream?groupId=%1&category=%2&materialId=%3")
                .arg(room->groupId())
                .arg(QString::fromUtf8(QUrl::toPercentEncoding(category)))
                .arg(QString::fromUtf8(QUrl::toPercentEncoding(materialId)));
            object.insert(QStringLiteral("streamUrl"), url);
        }
        return jsonResponse(object);
    }
    return jsonResponse({{QStringLiteral("ok"), false},
                         {QStringLiteral("error"), QStringLiteral("no active room")}});
}

QByteArray MonitorWeb::handleStream(const QUrlQuery& query,
                                    const QByteArray& rangeHeader,
                                    int* status,
                                    QByteArray* contentType,
                                    QByteArray* extraHeaders)
{
    const bool groupOk = query.hasQueryItem(QStringLiteral("groupId"));
    const std::uint32_t groupId =
        query.queryItemValue(QStringLiteral("groupId")).toUInt();
    const QString category = normalizeMediaCategory(
        query.queryItemValue(QStringLiteral("category")));
    // QUrlQuery keeps reserved characters such as "%2C" encoded when built
    // from a QUrl; decode once before resolving the room material path.
    const QString materialId = QUrl::fromPercentEncoding(
        query.queryItemValue(QStringLiteral("materialId")).trimmed().toUtf8());
    std::string error;
    if (category.isEmpty() ||
        !validateMediaRelativePath(category, materialId, &error)) {
        *status = 400;
        return {};
    }
    QString resolved;
    for (const auto& room : registry_.rooms()) {
        if (groupOk && room->groupId() != groupId) {
            continue;
        }
        const QString candidate =
            resolveMediaPath(room->mediaRoot(), category, materialId);
        if (!candidate.isEmpty() && QFileInfo::exists(candidate)) {
            resolved = candidate;
            break;
        }
    }
    if (resolved.isEmpty()) {
        *status = 404;
        return {};
    }
    QFile file(resolved);
    if (!file.open(QIODevice::ReadOnly)) {
        *status = 404;
        return {};
    }
    const qint64 size = file.size();
    if (size <= 0) {
        *status = 404;
        return {};
    }
    const QString suffix = QFileInfo(resolved).suffix().toLower();
    if (suffix == QStringLiteral("mp4")) {
        *contentType = "video/mp4";
    } else if (suffix == QStringLiteral("webm")) {
        *contentType = "video/webm";
    } else if (suffix == QStringLiteral("ogg") ||
               suffix == QStringLiteral("oga")) {
        *contentType = "video/ogg";
    } else if (suffix == QStringLiteral("mov")) {
        *contentType = "video/quicktime";
    } else if (suffix == QStringLiteral("mkv")) {
        *contentType = "video/x-matroska";
    } else if (suffix == QStringLiteral("mp3")) {
        *contentType = "audio/mpeg";
    } else {
        *contentType = "application/octet-stream";
    }
    qint64 start = 0;
    qint64 end = size - 1;
    bool partial = false;
    if (!rangeHeader.isEmpty()) {
        QByteArray range = rangeHeader.trimmed();
        if (range.toLower().startsWith("bytes=")) {
            range = range.mid(6).trimmed();
            const int dash = range.indexOf('-');
            bool startOk = false;
            bool endOk = false;
            const qint64 reqStart = dash > 0
                ? range.left(dash).trimmed().toLongLong(&startOk)
                : 0;
            const QByteArray endText = dash >= 0
                ? range.mid(dash + 1).trimmed()
                : QByteArray();
            const qint64 reqEnd = endText.isEmpty()
                ? size - 1
                : endText.toLongLong(&endOk);
            bool valid = startOk && reqStart >= 0 && reqStart < size;
            if (valid && !endText.isEmpty() && (!endOk || reqEnd < reqStart)) {
                valid = false;
            }
            if (!valid) {
                *status = 416;
                *extraHeaders = "Content-Range: bytes */" +
                    QByteArray::number(size) + "\r\n";
                extraHeaders->append("Accept-Ranges: bytes\r\n");
                return {};
            }
            start = reqStart;
            end = qMin(reqEnd, size - 1);
            partial = true;
        }
    }
    // Cap each slice so large videos stream progressively without spikes.
    constexpr qint64 kMaxSlice = 8 * 1024 * 1024;
    end = qMin(end, start + kMaxSlice - 1);
    const qint64 length = end - start + 1;
    file.seek(start);
    QByteArray body = file.read(length);
    *extraHeaders = "Accept-Ranges: bytes\r\n";
    if (partial) {
        *extraHeaders += "Content-Range: bytes " +
            QByteArray::number(start) + "-" + QByteArray::number(end) +
            "/" + QByteArray::number(size) + "\r\n";
        *status = 206;
    }
    return body;
}

QByteArray MonitorWeb::handlePost(const QString& path,
                                  const QByteArray& body,
                                  const QUrlQuery& query)
{
    if (path == QStringLiteral("/api/command")) {
        return handleCommand(body);
    }
    if (path == QStringLiteral("/api/upload")) {
        return handleUpload(body, query);
    }
    if (path != QStringLiteral("/api/file-command")) {
        return jsonResponse({{QStringLiteral("ok"), false},
                             {QStringLiteral("error"), QStringLiteral("unknown endpoint")}});
    }
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
    if (!doc.isObject()) {
        return jsonResponse({{QStringLiteral("ok"), false},
                             {QStringLiteral("error"), QStringLiteral("invalid JSON body")}});
    }
    QJsonObject request = doc.object();
    const std::uint32_t groupId =
        request.value(QStringLiteral("groupId")).toVariant().toUInt();
    for (const auto& room : registry_.rooms()) {
        if (room->groupId() != groupId) {
            continue;
        }
        request.insert(QStringLiteral("groupId"), static_cast<qint64>(groupId));
        return room->handleControlLine(
            QJsonDocument(request).toJson(QJsonDocument::Compact));
    }
    return jsonResponse({{QStringLiteral("ok"), false},
                         {QStringLiteral("error"), QStringLiteral("room not found")}});
}

QByteArray MonitorWeb::handleCommand(const QByteArray& body)
{
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
    if (!doc.isObject()) {
        return jsonResponse({{QStringLiteral("ok"), false},
                             {QStringLiteral("error"), QStringLiteral("invalid JSON body")}});
    }
    QJsonObject request = doc.object();
    const std::uint32_t groupId =
        request.value(QStringLiteral("groupId")).toVariant().toUInt();
    for (const auto& room : registry_.rooms()) {
        if (room->groupId() != groupId) {
            continue;
        }
        QJsonObject command;
        static std::uint64_t seq = 800000;
        command.insert(QStringLiteral("kind"), QStringLiteral("player.command"));
        command.insert(QStringLiteral("schemaVersion"),
                       spgs::control::kPlayerCommandSchemaVersion);
        command.insert(QStringLiteral("seq"), static_cast<qint64>(++seq));
        command.insert(QStringLiteral("deviceAddress"),
                       QString::fromStdString(room->deviceAddress()));
        command.insert(QStringLiteral("groupId"), static_cast<qint64>(groupId));
        command.insert(QStringLiteral("primaryGuid"),
                       QString::fromStdString(room->statusView().primaryGuid));
        command.insert(QStringLiteral("cardId"),
                       request.value(QStringLiteral("cardId")));
        command.insert(QStringLiteral("action"),
                       request.value(QStringLiteral("action")));
        command.insert(QStringLiteral("scope"), QStringLiteral("all"));
        command.insert(QStringLiteral("params"),
                       request.value(QStringLiteral("params")).toObject());
        const QByteArray reply = room->handleControlLine(
            QJsonDocument(command).toJson(QJsonDocument::Compact));
        ManagementLog::instance().append(
            QStringLiteral("INFO"), QStringLiteral("Remote"),
            QStringLiteral("group=%1 web command card=%2 action=%3 reply=%4")
                .arg(groupId)
                .arg(request.value(QStringLiteral("cardId")).toString())
                .arg(request.value(QStringLiteral("action")).toString())
                .arg(QString::fromUtf8(reply.left(240))));
        return reply;
    }
    return jsonResponse({{QStringLiteral("ok"), false},
                         {QStringLiteral("error"), QStringLiteral("room not found")}});
}

QByteArray MonitorWeb::handleUpload(const QByteArray& body,
                                    const QUrlQuery& query)
{
    const std::uint32_t groupId = query.queryItemValue(QStringLiteral("groupId")).toUInt();
    const QString category = normalizeMediaCategory(
        query.queryItemValue(QStringLiteral("category")));
    const QString relativePath =
        query.queryItemValue(QStringLiteral("path")).trimmed();
    std::string error;
    if (!validateMediaRelativePath(category, relativePath, &error)) {
        return jsonResponse({{QStringLiteral("ok"), false},
                             {QStringLiteral("error"),
                              QString::fromStdString(error)}});
    }
    if (body.isEmpty() || body.size() > 256 * 1024 * 1024) {
        return jsonResponse({{QStringLiteral("ok"), false},
                             {QStringLiteral("error"), QStringLiteral("invalid upload size")}});
    }
    for (const auto& room : registry_.rooms()) {
        if (room->groupId() != groupId) {
            continue;
        }
        const QString target = resolveMediaPath(
            room->mediaRoot(), category, relativePath);
        if (target.isEmpty()) {
            return jsonResponse({{QStringLiteral("ok"), false},
                                 {QStringLiteral("error"),
                                  QStringLiteral("invalid upload path")}});
        }
        QFile file(target);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            return jsonResponse({{QStringLiteral("ok"), false},
                                 {QStringLiteral("error"), file.errorString()}});
        }
        file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                            QFileDevice::ReadGroup | QFileDevice::ReadOther);
        if (file.write(body) != body.size()) {
            return jsonResponse({{QStringLiteral("ok"), false},
                                 {QStringLiteral("error"), QStringLiteral("short write")}});
        }
        file.close();
        ManagementLog::instance().append(
            QStringLiteral("INFO"), QStringLiteral("FileServer"),
            QStringLiteral("group=%1 uploaded category=%2 path=%3 bytes=%4")
                .arg(groupId).arg(category).arg(relativePath).arg(body.size()));
        return jsonResponse({{QStringLiteral("ok"), true},
                             {QStringLiteral("groupId"), static_cast<qint64>(groupId)},
                             {QStringLiteral("category"), category},
                             {QStringLiteral("path"), relativePath},
                             {QStringLiteral("size"), static_cast<qint64>(body.size())}});
    }
    return jsonResponse({{QStringLiteral("ok"), false},
                         {QStringLiteral("error"), QStringLiteral("room not found")}});
}

QByteArray MonitorWeb::roomsJson()
{
    QJsonArray array;
    for (const auto& room : registry_.rooms()) {
        QJsonObject object;
        object.insert(QStringLiteral("groupId"), static_cast<qint64>(room->groupId()));
        object.insert(QStringLiteral("roomId"), static_cast<qint64>(room->roomId()));
        object.insert(QStringLiteral("mediaRoot"), room->mediaRoot());
        object.insert(QStringLiteral("deviceAddress"),
                      QString::fromStdString(room->deviceAddress()));
        object.insert(QStringLiteral("clientPort"), room->clientPort());
        object.insert(QStringLiteral("controlPort"), room->controlPort());
        object.insert(QStringLiteral("uplinkEnabled"), room->uplinkEnabled());
        const PlayerStatusView view = room->statusView();
        object.insert(QStringLiteral("waitingNewPrimary"), view.waitingNewPrimary);
        object.insert(QStringLiteral("memberCount"),
                      static_cast<qint64>(view.memberCount));
        object.insert(QStringLiteral("replicaCount"),
                      static_cast<qint64>(view.replicaCount));
        object.insert(QStringLiteral("maxReplicasPerRoom"),
                      static_cast<qint64>(room->maxReplicasPerRoom()));
        object.insert(QStringLiteral("maxRooms"),
                      static_cast<qint64>(registry_.maxRooms()));
        object.insert(QStringLiteral("frameCount"),
                      static_cast<qint64>(room->frameRelay().latestFrames().size()));
        array.append(object);
    }
    return jsonArrayResponse(array);
}

QByteArray MonitorWeb::playersJson()
{
    QJsonArray array;
    for (const auto& room : registry_.rooms()) {
        const PlayerStatusView view = room->statusView();
        QJsonObject roomObject = view.toJson();
        QJsonArray members = roomObject.value(QStringLiteral("members")).toArray();
        for (QJsonValueRef value : members) {
            QJsonObject member = value.toObject();
            member.insert(QStringLiteral("hasFrame"),
                          !room->frameRelay().latestFrame(
                              member.value(QStringLiteral("guid"))
                                  .toString().toStdString()).isEmpty());
            value = member;
        }
        roomObject.insert(QStringLiteral("members"), members);
        array.append(roomObject);
    }
    return jsonArrayResponse(array);
}

QByteArray MonitorWeb::filesJson(const QUrlQuery& query)
{
    const bool groupOk = query.hasQueryItem(QStringLiteral("groupId"));
    const std::uint32_t groupId =
        query.queryItemValue(QStringLiteral("groupId")).toUInt();
    const QString categoryInput =
        query.queryItemValue(QStringLiteral("category"));
    const QString category = normalizeMediaCategory(categoryInput);
    const bool incoming = query.queryItemValue(QStringLiteral("incoming")) ==
                          QStringLiteral("1");
    QJsonArray array;
    for (const auto& room : registry_.rooms()) {
        if (groupOk && room->groupId() != groupId) {
            continue;
        }
        const QStringList categories = category.isEmpty()
            ? QStringList{QStringLiteral("音频"), QStringLiteral("视频"),
                          QStringLiteral("灯光")}
            : QStringList{category};
        for (const QString& cat : categories) {
            const QString dir = incoming
                ? QDir(room->mediaRoot()).filePath(
                      QStringLiteral("incoming/") + cat)
                : QDir(room->mediaRoot()).filePath(cat);
            QDir qdir(dir);
            if (!qdir.exists()) {
                continue;
            }
            for (const QFileInfo& info : qdir.entryInfoList(
                     QDir::Files | QDir::NoDotAndDotDot, QDir::Name)) {
                if (info.fileName().endsWith(QStringLiteral(".part"))) {
                    continue; // incomplete upload fragment
                }
                QJsonObject entry;
                entry.insert(QStringLiteral("groupId"),
                             static_cast<qint64>(room->groupId()));
                entry.insert(QStringLiteral("roomId"),
                             static_cast<qint64>(room->roomId()));
                entry.insert(QStringLiteral("category"), cat);
                entry.insert(QStringLiteral("path"), info.fileName());
                entry.insert(QStringLiteral("size"),
                             static_cast<qint64>(info.size()));
                entry.insert(QStringLiteral("incoming"), incoming);
                array.append(entry);
            }
        }
    }
    return jsonArrayResponse(array);
}

QByteArray MonitorWeb::dispatchProgressJson(const QString& batchId)
{
    QJsonArray array;
    for (const auto& room : registry_.rooms()) {
        const QJsonArray entries = room->dispatchProgressJson(batchId);
        for (const QJsonValue& value : entries)
            array.append(value);
    }
    return jsonResponse({{QStringLiteral("ok"), true},
                         {QStringLiteral("entries"), array}});
}

QByteArray MonitorWeb::logsJson(const QUrlQuery& query)
{
    const int limit = query.queryItemValue(QStringLiteral("limit")).toInt();
    return jsonArrayResponse(ManagementLog::instance().toJson(limit > 0 ? limit : 200));
}

QByteArray MonitorWeb::renderWall()
{
    QByteArray html = R"HTML(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<title>SharePanel 音视频管理服务器</title>
<style>
*{box-sizing:border-box;scrollbar-width:thin;scrollbar-color:#3b4c63 #141b25}
::-webkit-scrollbar{width:9px;height:9px}
::-webkit-scrollbar-track{background:#141b25}
::-webkit-scrollbar-thumb{background:#3b4c63;border:2px solid #141b25;border-radius:6px}
::-webkit-scrollbar-thumb:hover{background:#526a86}
::-webkit-scrollbar-corner{background:#141b25}
body{margin:0;height:100vh;display:flex;flex-direction:column;background:#0d1117;color:#e6edf3;font:13px/1.45 "Segoe UI",sans-serif;overflow:hidden;color-scheme:dark}
header{min-height:48px;padding:8px 16px;background:#161b22;border-bottom:1px solid #2a3444;display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px;flex-shrink:0}
header>div{display:flex;align-items:center;gap:4px;flex-wrap:wrap}
h1{margin:0;font-size:16px;font-weight:600;color:#f0f6fc;white-space:nowrap}
h2{margin:0;font-size:13px;font-weight:600;color:#9be0ff;padding:8px 10px;background:#161b22;border-bottom:1px solid #2a3444}
.badge{background:#1f3a56;color:#9be0ff;border-radius:4px;padding:2px 8px;font-size:12px;margin-left:8px;white-space:nowrap}
button{background:#212b3a;color:#dbe6f5;border:1px solid #334258;border-radius:4px;padding:4px 10px;font-size:12px;cursor:pointer;white-space:nowrap}
button:hover{background:#2c405c;border-color:#3d82c4}
button.primary{background:#1f6feb;border-color:#1f6feb;color:#fff}
button.danger{background:#7d2a2a;border-color:#a13a3a;color:#fff}
input,select{background:#0d1117;color:#e6edf3;border:1px solid #303b4d;border-radius:4px;padding:4px 8px;font-size:12px}
main{flex:1;display:flex;min-height:0}
aside{background:#111722;border-right:1px solid #263248;display:flex;flex-direction:column;min-height:0}
aside.right{border-right:none;border-left:1px solid #263248}
aside.left{width:250px}.side{width:250px}
.pane{padding:8px;display:flex;flex-direction:column;gap:6px;min-height:0}
.row{display:flex;gap:6px;align-items:center;flex-wrap:wrap}
.row>*{min-width:0}
.search{width:100%}
.list{overflow-y:auto;flex:1;border:1px solid #243146;border-radius:4px;background:#0d1117}
.item{padding:6px 8px;border-bottom:1px solid #1c2637;cursor:pointer;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.item:hover{background:#1b283c}
.item.sel{background:#1f3a56;color:#fff}
.item small{color:#7f90aa;margin-left:6px}
.center{flex:1;display:flex;flex-direction:column;min-width:0;padding:8px;gap:8px}
.toolbar{display:flex;gap:8px;align-items:center;flex-wrap:wrap;background:#131b29;border:1px solid #263248;border-radius:6px;padding:8px}
.wall{flex:1;display:grid;grid-template-columns:repeat(4,minmax(0,1fr));grid-template-rows:repeat(4,minmax(0,1fr));gap:8px;min-height:0}
.cell{background:#05070b;border:1px solid #28354d;border-radius:6px;position:relative;overflow:hidden;display:flex;align-items:center;justify-content:center;cursor:pointer}
.cell.primary{border-color:#2d8fd0;box-shadow:inset 0 0 0 1px #2d8fd055}
.cell.sel{outline:2px solid #f0b429}
.cell img,.cell video{width:100%;height:100%;object-fit:contain}
.cell video{display:none;background:#05070b}
.cell.video-mode video{display:block}
.cell.video-mode img,.cell.video-mode .nosig{display:none}
.cell .nosig{color:#7f8ea6;font-size:15px;font-weight:600}
.cell .cap{position:absolute;left:0;right:0;bottom:0;padding:3px 6px;background:#0d1117cc;font-size:11px;color:#dbe6f5;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.cell .tip{position:absolute;left:6px;top:6px;max-width:calc(100% - 12px);max-height:calc(100% - 12px);overflow:auto;padding:6px 8px;background:#0b1220f2;border:1px solid #3a4d6b;border-radius:4px;color:#dbe6f5;font-size:11px;line-height:1.45;white-space:pre-wrap;word-break:break-all;opacity:0;visibility:hidden;transition:opacity .12s;pointer-events:none;z-index:4}
.cell:hover .tip{opacity:1;visibility:visible}
.tag{display:inline-block;border-radius:3px;padding:0 5px;margin-right:4px;font-size:10px}
.tag.on{background:#1b5e3a;color:#9ff0c2}.tag.off{background:#66302f;color:#ffc1bc}.tag.wait{background:#6b541c;color:#ffe09a}
.toast{position:fixed;right:16px;top:56px;background:#1f6feb;color:#fff;padding:6px 12px;border-radius:4px;display:none;z-index:9}
</style></head><body>
<header>
  <div><b>SharePanel 音视频管理服务器</b><span class="badge" id="summary">loading...</span></div>
  <div class="row"><span class="badge" id="wsState">WS 连接中</span>
    <select id="roomSelect"></select>
    <button onclick="refresh()">刷新</button></div>
</header>
<main>
  <aside class="left">
    <h2>素材库</h2>
    <div class="pane">
      <div class="row"><button id="catAll" onclick="setCategory('')">全部</button><button id="catVideo" onclick="setCategory('视频')">视频</button><button id="catAudio" onclick="setCategory('音频')">音频</button><button id="catLight" onclick="setCategory('灯光')">灯光</button></div>
      <input class="search" id="searchInput" placeholder="搜索素材..." oninput="renderMaterials()">
      <div class="list" id="materialList"></div>
      <div class="row"><input type="file" id="uploadInput" style="display:none" onchange="uploadMaterial()">
        <button onclick="document.getElementById('uploadInput').click()">添加素材</button>
        <button onclick="pushMaterial()">推送素材到全部终端</button></div>
    </div>
  </aside>
  <section class="center">
    <div class="toolbar">
      <b>监控电视墙</b><span class="badge" id="wallInfo"></span>
      <span style="flex:1"></span>
      <button class="primary" onclick="sendCard('av.cmd.play','play',{value:1})">全部播放</button>
      <button onclick="sendCard('av.cmd.pause','pause',{value:0})">全部停止</button>
      <button onclick="sendCard('av.cmd.mute','mute',{value:1})">全部静音</button>
      <button onclick="sendCard('av.cmd.mute','mute',{value:0})">全部取消静音</button>
      <button onclick="loadSelectedMaterial()">加载选中素材</button>
    </div>
    <div class="wall" id="wallGrid"></div>
  </section>
  <aside class="right">
    <h2>播放器连接</h2>
    <div class="pane">
      <div class="row"><span class="badge" id="playerCount">0</span><span style="flex:1"></span>
        <button onclick="sendCard('av.cmd.volume','volume',{value:66})">音量 66</button></div>
      <div class="list" id="playerList"></div>
      <div class="row"><button onclick="sendCard('av.cmd.play','play',{value:1})">选中播放</button>
        <button onclick="sendCard('av.cmd.pause','pause',{value:0})">选中停止</button></div>
    </div>
  </aside>
</main>
<div class="toast" id="toast"></div>
<script>
const esc=s=>String(s??'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
let rooms=[],players=[],files=[],materialList=[],groupId=0,category='',selectedGuid='',selectedMaterial='',selectedCategory='';
function toast(msg){const t=document.getElementById('toast');t.textContent=msg;t.style.display='block';setTimeout(()=>t.style.display='none',2600)}
async function api(path,opts){const r=await fetch(path,opts);return r.json()}
function setCategory(c){category=c;renderMaterials()}
function selectRoom(id){groupId=Number(id);selectedGuid='';selectedMaterial='';selectedCategory='';refresh()}
function selectGuid(g){selectedGuid=g;renderWall();renderPlayerList()}
function selectMaterial(i){const f=materialList[i];if(!f)return;selectedMaterial=f.path;selectedCategory=f.category;toast('选中素材: '+f.category+'/'+f.path);renderMaterials()}
async function loadSelectedMaterial(){
  if(!selectedMaterial){toast('请先在左侧素材库选中素材');return}
  await sendCard('av.cmd.loadfile','load_media',
    {materialId:selectedMaterial,category:selectedCategory||'视频',value:1});
}
async function sendCard(cardId,action,params){
  if(!groupId){toast('未选择房间');return}
  const resp=await api('/api/command',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({groupId,cardId,action,params:params||{}})});
  toast('命令 '+action+': '+(resp.ok?'已受理':'拒绝 '+esc(resp.error)));
  setTimeout(refresh,300);
}
async function uploadMaterial(){
  const input=document.getElementById('uploadInput');const file=input.files[0];
  if(!file||!groupId){toast('请先选择房间与文件');return}
  const cat=category||'视频';
  const resp=await api('/api/upload?groupId='+groupId+'&category='+encodeURIComponent(cat)+'&path='+encodeURIComponent(file.name),
    {method:'POST',headers:{'Content-Type':'application/octet-stream'},body:file});
  toast('上传 '+file.name+': '+(resp.ok?'成功':'失败 '+esc(resp.error)));
  input.value='';refresh();
}
async function pushMaterial(){
  if(!selectedMaterial||!groupId){toast('请先选中素材');return}
  const view=players.find(p=>p.groupId===groupId)||{};
  const members=(view.members||[]).filter(m=>m.guid);
  if(!members.length){toast('当前房间没有在线终端');return}
  const fs=await api('/api/fileserver-state');
  const room=rooms.find(r=>r.groupId===groupId)||{};
  const roomDir='room-'+room.roomId+'-'+groupId;
  const item=materialList.find(x=>x.path===selectedMaterial&&x.category===selectedCategory)
    ||files.find(x=>x.groupId===groupId&&x.path===selectedMaterial);
  const cat=item?item.category:(selectedCategory||category||'视频');
  const payloadFiles=[{category:cat,path:selectedMaterial,size:item?item.size:0}];
  let ok=0;
  for(const m of members){
    const resp=await api('/api/file-command',{method:'POST',headers:{'Content-Type':'application/json'},
      body:JSON.stringify({kind:'file.command',groupId,op:'fileserver-pull',roomDir,
        targetGuid:m.guid,fileserverHost:location.hostname,
        fileserverPort:fs.protoPort,fileserverGuid:fs.sdkGuid,files:payloadFiles})});
    if(resp.ok) ok++;
  }
  toast('已通知 '+ok+'/'+members.length+' 个终端直连文件服务器拉取素材');
  refresh();
}
function renderRooms(){
  const sel=document.getElementById('roomSelect');
  const prev=sel.value;
  sel.innerHTML=rooms.map(r=>'<option value="'+r.groupId+'">房间 '+r.roomId+' / 分组 '+r.groupId+'</option>').join('');
  if(rooms.some(r=>String(r.groupId)===prev))sel.value=prev;
  else if(rooms.length)sel.value=String(rooms[0].groupId);
  groupId=Number(sel.value)||0;
  const maxRooms=rooms.length?rooms[0].maxRooms:0;
  const total=players.reduce((s,p)=>s+(p.members||[]).length,0);
  document.getElementById('summary').textContent='rooms='+rooms.length+'/'+maxRooms+' players='+total;
}
function renderMaterials(){
  const key=document.getElementById('searchInput').value.trim().toLowerCase();
  const list=files.filter(f=>f.groupId===groupId).filter(f=>!category||f.category===category)
    .filter(f=>!key||f.path.toLowerCase().includes(key));
  materialList=list;
  document.getElementById('materialList').innerHTML=list.map((f,i)=>{
    const sel=(selectedMaterial===f.path&&selectedCategory===f.category)?' sel':'';
    return '<div class="item'+sel+'" onclick="selectMaterial('+i+')">'
      +esc(f.path)+' <small>'+esc(f.category)+' '+Math.ceil(f.size/1024)+'KB</small></div>';
  }).join('')||'<div class="item" style="color:#7f8ea6">暂无素材</div>';
}
let wallBuilt=false,mediaState=null,syncAnchor=null;
function initWall(){
  const grid=document.getElementById('wallGrid');
  let html='';
  for(let i=0;i<16;i++){
    html+='<div class="cell" id="cell'+i+'"><video muted playsinline preload="auto" loop></video>'
      +'<img style="display:none" alt=""><span class="nosig">无信号</span><div class="cap"></div><div class="tip"></div></div>';
  }
  grid.innerHTML=html;
  wallBuilt=true;
}
// Frame-level sync: all players and the Web TV wall seek to the same
// host monotonic clock anchor (startAtHostMonoUs) carried by the command.
function alignVideo(v,playing){
  if(v.readyState<1||!syncAnchor) return;
  const hostNowMs=syncAnchor.hostNowMs+(performance.now()-syncAnchor.t0);
  let target=(hostNowMs-syncAnchor.startAtMs)/1000;
  if(v.duration>0&&isFinite(v.duration)) target=((target%v.duration)+v.duration)%v.duration;
  const diff=target-v.currentTime;
  if(Math.abs(diff)>0.25){
    try{v.currentTime=target}catch(_){}
    v.playbackRate=1;
  }else if(Math.abs(diff)>0.025){
    // Gently correct small drift with playbackRate instead of repeated seeks,
    // keeping the video continuous while converging to frame-level sync.
    v.playbackRate=Math.max(0.9,Math.min(1.1,1+diff/2));
  }else{
    v.playbackRate=1;
  }
  if(playing){if(v.paused) v.play().catch(()=>{})}
  else if(!v.paused) v.pause();
}
function applyMediaState(st,rttMs){
  if(!wallBuilt) return;
  const active=st&&st.ok&&st.streamReady&&st.streamUrl&&st.materialId;
  const url=active?st.streamUrl:'';
  const playing=active?!!st.playing:false;
  // Compensate half of the HTTP round trip so the Web wall shares the exact
  // host clock anchor used by the primary and replica players.
  syncAnchor=active?{
    hostNowMs:Number(st.serverNowUs||0)/1000+Number(rttMs||0)/2,
    startAtMs:Number(st.startAtHostMonoUs||0)/1000,
    t0:performance.now()
  }:null;
  document.querySelectorAll('#wallGrid .cell').forEach(cell=>{
    const v=cell.querySelector('video');
    const guid=cell.dataset.guid||'';
    if(active&&guid){
      if(v.dataset.src!==url){v.dataset.src=url;v.src=url;v.load()}
      if(!cell.classList.contains('video-mode')) cell.classList.add('video-mode');
      v.onloadedmetadata=()=>alignVideo(v,playing);
      alignVideo(v,playing);
    }else{
      cell.classList.remove('video-mode');
      if(v.dataset.src){v.pause();v.removeAttribute('src');v.dataset.src='';v.load()}
    }
  });
}
async function syncPlayback(){
  if(!wallBuilt) return;
  try{
    const tReq=performance.now();
    const st=await api('/api/playback-state?groupId='+groupId);
    const rttMs=performance.now()-tReq;
    const prev=mediaState||{};
    const changed=st.playbackId!==prev.playbackId||st.materialId!==prev.materialId
      ||st.playing!==prev.playing||st.streamUrl!==prev.streamUrl
      ||st.streamReady!==prev.streamReady;
    mediaState=st;
    if(changed) applyMediaState(st,rttMs);
    else if(st.ok&&st.streamReady&&st.streamUrl){
      document.querySelectorAll('#wallGrid .cell.video-mode video')
        .forEach(v=>alignVideo(v,!!st.playing));
    }
  }catch(_){}
}
function renderWall(){
  if(!wallBuilt) initWall();
  const view=players.find(p=>p.groupId===groupId)||{};
  const members=(view.members||[]).slice().sort((a,b)=>(b.primary?1:0)-(a.primary?1:0));
  const cells=document.querySelectorAll('#wallGrid .cell');
  for(let i=0;i<16;i++){
    const cell=cells[i],m=members[i];
    const wasVideo=cell.classList.contains('video-mode');
    cell.className='cell'+(wasVideo?' video-mode':'')+(m?(m.primary?' primary ':'')+(selectedGuid===m.guid?' sel':''):'');
    if(!m){cell.dataset.guid='';cell.onclick=null;cell.querySelector('.cap').textContent='';cell.querySelector('.tip').textContent='';continue}
    const role=m.primary?'<span class="tag on">主播</span>':'<span class="tag">分播</span>';
    const state=m.playing?'<span class="tag on">播放</span>':'<span class="tag off">待机</span>';
    const wait=m.waitingNewPrimary?'<span class="tag wait">等待新主播</span>':'';
    cell.dataset.guid=m.guid;
    cell.onclick=()=>selectGuid(m.guid);
    cell.querySelector('.cap').innerHTML=role+state+wait+esc(m.name||m.guid);
    cell.querySelector('.tip').textContent=[
      (m.primary?'主播':'分播')+' · '+(m.name||m.guid),
      'GUID: '+m.guid,
      '状态: '+(m.waitingNewPrimary?'等待新主播':(m.playing?'播放':'待机'))+' / '+(m.connState||'-'),
      '素材: '+(m.materialId||'无'),
      '卡片: '+(m.cardId||'-')+'  动作: '+(m.action||'-'),
      '位置: '+(Number(m.positionUs||0)/1000000).toFixed(2)+'s',
      '版本: epoch='+(m.epoch||0)+' playback='+(m.playbackId||0)+' rev='+(m.controlRev||0),
      '事件: applied='+(m.appliedEvents||0)+' rejected='+(m.rejectedEvents||0),
      '画面: '+(m.frameSource||'none')+' '+(m.fps||0)+'fps',
      m.lastError?('错误: '+m.lastError):''
    ].filter(Boolean).join('\n');
    const img=cell.querySelector('img');
    if(!wasVideo){
      if(m.hasFrame){
        const want='/api/frame?groupId='+groupId+'&guid='+encodeURIComponent(m.guid)+'&t='+Date.now();
        img.style.display='block';
        if(img.dataset.src!==want){img.dataset.src=want;img.src=want}
      }else{img.style.display='none';img.dataset.src=''}
    }
  }
  const room=rooms.find(r=>r.groupId===groupId)||{};
  document.getElementById('wallInfo').textContent='device='+(room.deviceAddress||'-')
    +(mediaState&&mediaState.ok&&mediaState.streamReady&&mediaState.materialId
      ?' | 媒体播放器 帧同步 '+(mediaState.playing?'播放':'已暂停')+' '+mediaState.materialId.slice(0,20):'')
    +' replicas='+(room.replicaCount||0)+'/'+(room.maxReplicasPerRoom||0)
    +' waiting='+(view.waitingNewPrimary?'YES':'NO');
}
function renderPlayerList(){
  const view=players.find(p=>p.groupId===groupId)||{};
  const members=view.members||[];
  document.getElementById('playerCount').textContent=members.length+' 在线';
  document.getElementById('playerList').innerHTML=members.map(m=>{
    const tag=m.primary?'<span class="tag on">主播</span>':'<span class="tag">分播</span>';
    const state=m.playing?'<span class="tag on">播放</span>':'<span class="tag off">待机</span>';
    return '<div class="item'+(selectedGuid===m.guid?' sel':'')+'" onclick="selectGuid(\''+esc(m.guid)+'\')">'
      +tag+state+esc(m.name||m.guid)+'<small>'+esc(m.connState)+'</small></div>';
  }).join('')||'<div class="item" style="color:#7f8ea6">无在线播放器</div>';
}
async function refresh(){
  try{
    const tReq=performance.now();
    const [r,p,f,s]=await Promise.all([
      api('/api/rooms'),api('/api/players'),api('/api/files?groupId='+groupId),
      api('/api/playback-state?groupId='+groupId)]);
    const rttMs=performance.now()-tReq;
    rooms=r;players=p;files=f;mediaState=s;
    renderRooms();renderMaterials();renderWall();renderPlayerList();applyMediaState(s,rttMs);
  }catch(e){document.getElementById('wsState').textContent='刷新失败'}
}
function connectWs(){
  const proto=location.protocol==='https:'?'wss:':'ws:';
  const ws=new WebSocket(proto+'//'+location.hostname+':'+__WS_PORT__+'/ws/monitor');
  ws.onopen=()=>document.getElementById('wsState').textContent='WS 已连接';
  ws.onclose=()=>{document.getElementById('wsState').textContent='WS 断开';setTimeout(connectWs,3000)};
  ws.onmessage=e=>{try{const d=JSON.parse(e.data);if(d.kind==='monitor.tick')refresh()}catch(_){}};
}
refresh();connectWs();setInterval(refresh,3000);setInterval(syncPlayback,200);
</script></body></html>)HTML";
    html.replace("__WS_PORT__",
                 QByteArray::number(wsPort() ? wsPort()
                                             : static_cast<quint16>(port() + 1)));
    return html;
}

} // namespace spgs::control
