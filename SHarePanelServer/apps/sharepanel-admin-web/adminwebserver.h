#pragma once

#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <QByteArray>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QPair>
#include <QProcess>
#include <QSharedPointer>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>

#include "SharePanel/Group/GroupTypes.h"
#include "SharePanel/SDK/SharePanelServerSdk.h"
#include "SharePanel/Logging/UnifiedLog.h"
#include "SharePanel/Supervisor/SupervisorControl.h"

#include "accessconsolemonitor.h"

#if defined(SHAREPANEL_ENABLE_DROGON_WEB) && defined(__linux__)
#define SHAREPANEL_ADMINWEB_DROGON 1
#include "SharePanel/Web/DrogonQtBridge.h"
#include <iostream>
#endif

namespace spadmin {

using namespace sc;
using namespace sc::sdk;
using Result = sdk::Result;

constexpr qint64 kMaxHeaderBytes = 64 * 1024;
constexpr qint64 kMaxBodyBytes = 1024 * 1024;
constexpr qint64 kSessionLifetimeMs = 12 * 60 * 60 * 1000LL;

struct HttpConnection {
    explicit HttpConnection(QTcpSocket* socketValue) : socket(socketValue) {}

    QTcpSocket* socket = nullptr;
    QByteArray buffer;
    QByteArray requestBody;
    QString method;
    QString target;
    QHash<QString, QString> headers;
    QString remoteAddress;
    bool headersParsed = false;
    bool finished = false;
    qint64 contentLength = 0;
    // Detached response capture for the optional Drogon parallel Web stack;
    // legacy QTcpServer responses are unchanged.
    bool detached = false;
    int responseStatus = 200;
    QByteArray responseContentType;
    QByteArray responseBody;
    QByteArray responseExtraHeaders;
};

using ConnectionPtr = QSharedPointer<HttpConnection>;

QString envString(const char* name, const QString& fallback) {
    const QByteArray value = qgetenv(name);
    return value.isEmpty() ? fallback : QString::fromUtf8(value);
}

quint16 envPort(const char* name, quint16 fallback) {
    bool ok = false;
    const quint16 value = static_cast<quint16>(envString(name, QString::number(fallback)).toUInt(&ok));
    return ok && value != 0 ? value : fallback;
}

QString envFirst(std::initializer_list<const char*> names, const QString& fallback) {
    for (const char* name : names) {
        const QByteArray value = qgetenv(name);
        if (!value.isEmpty()) {
            return QString::fromUtf8(value);
        }
    }
    return fallback;
}

std::uint32_t envUInt(const char* name, std::uint32_t fallback) {
    bool ok = false;
    const auto value = envString(name, QString()).toULong(&ok);
    return ok ? static_cast<std::uint32_t>(value) : fallback;
}

QJsonObject groupJson(const GroupInfo& group) {
    return QJsonObject{{QStringLiteral("groupId"), static_cast<qint64>(group.groupId)},
                       {QStringLiteral("account"), QString::fromStdString(group.account)},
                       {QStringLiteral("displayName"), QString::fromStdString(group.displayName)},
                       {QStringLiteral("programTypeId"), static_cast<qint64>(group.programTypeId)}};
}

QJsonObject clientAccountJson(const ClientAccountInfo& account) {
    return QJsonObject{
        {QStringLiteral("account"), QString::fromStdString(account.account)},
        {QStringLiteral("guid"), QString::fromStdString(account.guid)},
        {QStringLiteral("groupId"), static_cast<qint64>(account.groupId)},
        {QStringLiteral("displayName"), QString::fromStdString(account.displayName)},
        {QStringLiteral("enabled"), account.enabled},
        {QStringLiteral("programTypeId"), static_cast<qint64>(account.programTypeId)},
        {QStringLiteral("primary"), account.primary},
        {QStringLiteral("roleId"), static_cast<qint64>(account.roleId)},
        {QStringLiteral("roleName"), QString::fromStdString(account.roleName)}};
}

QJsonObject roleJson(const GroupRoleInfo& info) {
    return QJsonObject{
        {QStringLiteral("groupId"), static_cast<qint64>(info.groupId)},
        {QStringLiteral("roleId"), static_cast<qint64>(info.roleId)},
        {QStringLiteral("name"), QString::fromStdString(info.name)},
        {QStringLiteral("createdUs"), static_cast<qint64>(info.createdUs)}};
}

QJsonObject programTypeJson(const ProgramTypeInfo& info) {
    return QJsonObject{
        {QStringLiteral("id"), static_cast<qint64>(info.id)},
        {QStringLiteral("name"), QString::fromStdString(info.name)},
        {QStringLiteral("attributes"), QString::fromStdString(info.attributes)},
        {QStringLiteral("createdUs"), static_cast<qint64>(info.createdUs)}};
}

class AdminWebServer final : public QTcpServer {
public:
    struct Options {
        QString htmlPath;
        QString superHtmlPath;
        QString supervisorBin;
        QString supervisorConfig;
        QString logDir;
        QString databaseDriver;
        QString databasePath;
        quint16 webPort = 0;
        AccessConsoleMonitor* monitor = nullptr;
    };

    AdminWebServer(GroupAdminHandle admin, Options options, QObject* parent = nullptr)
        : QTcpServer(parent),
          admin_(std::move(admin)),
          options_(std::move(options)) {}
    ~AdminWebServer() override {
#ifdef SHAREPANEL_ADMINWEB_DROGON
        sc::web::DrogonQtBridge::shutdownAll();
#endif
    }

    struct WebResult {
        int status = 200;
        QByteArray contentType;
        QByteArray body;
        QByteArray extraHeaders;
    };

    // Runs the exact same legacy handleRequest() business logic for the
    // optional Drogon parallel Web stack without touching QTcpSocket.
    WebResult dispatch(const QString& method, const QString& target,
                       const QByteArray& body,
                       const QHash<QString, QString>& headers,
                       const QString& remoteAddress) {
        ConnectionPtr state(new HttpConnection(nullptr));
        state->detached = true;
        state->method = method;
        state->target = target;
        state->requestBody = body;
        state->headers = headers;
        state->remoteAddress = remoteAddress;
        handleRequest(state);
        return WebResult{state->responseStatus, state->responseContentType,
                         state->responseBody, state->responseExtraHeaders};
    }

    bool startDrogonUpgrade(quint16 port, const QString& host,
                            std::string* error = nullptr) {
#ifdef SHAREPANEL_ADMINWEB_DROGON
        if (port == 0) return true;
        sc::web::DrogonQtBridge::Options options;
        options.host = host.toStdString();
        options.port = port;
        options.serverName = "接入服务器";
        std::string bridgeError;
        if (!sc::web::DrogonQtBridge::start(
                options, this,
                [this](const sc::web::WebRequest& request) {
                    QHash<QString, QString> headers;
                    for (const auto& header : request.headers) {
                        headers.insert(QString::fromStdString(header.name),
                                       QString::fromStdString(header.value));
                    }
                    const WebResult result = dispatch(
                        QString::fromStdString(request.method),
                        QString::fromStdString(request.path + request.query),
                        QByteArray::fromStdString(request.body), headers,
                        QString::fromStdString(request.remoteAddress));
                    sc::web::WebResponse response;
                    response.status = result.status;
                    response.contentType = result.contentType.toStdString();
                    response.body = std::string(result.body.constData(),
                                                result.body.size());
                    for (const QByteArray& line : result.extraHeaders.split('\n')) {
                        const QByteArray trimmed = line.trimmed();
                        const QByteArray lower = trimmed.toLower();
                        if (lower.startsWith("set-cookie:")) {
                            response.headers.push_back(
                                {"set-cookie", trimmed.mid(11).trimmed().toStdString()});
                        } else if (lower.startsWith("access-control-allow-")) {
                            const int colon = trimmed.indexOf(':');
                            if (colon > 0) {
                                response.headers.push_back(
                                    {trimmed.left(colon).toStdString(),
                                     trimmed.mid(colon + 1).trimmed().toStdString()});
                            }
                        }
                    }
                    return response;
                },
                &bridgeError)) {
            if (error) *error = bridgeError;
            std::cerr << "failed to start drogon web: " << bridgeError << std::endl;
            return false;
        }
        std::cout << "DROGON_WEB_READY displayName=接入服务器 framework=drogon "
                     "url=http://127.0.0.1:" << port << "/ legacyPort="
                  << options_.webPort << std::endl;
        return true;
#else
        (void)port; (void)host; (void)error;
        return false;
#endif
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
                         [this, socket]() {
                             connections_.remove(socket);
                             socket->deleteLater();
                         });
    }

private:
    struct Session {
        qint64 expiresMs = 0;
        std::string superAccount;
        std::string superPassword;
    };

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
            if (state->contentLength > kMaxBodyBytes) {
                sendError(state, 413, QStringLiteral("请求体过大"));
                return;
            }
        }
        if (state->contentLength > 0) {
            if (state->buffer.size() < state->contentLength) {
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
            if (state->buffer.size() > kMaxHeaderBytes) {
                sendError(state, 431, QStringLiteral("请求头过大"));
            }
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
            sendError(state, 400, QStringLiteral("空请求"));
            return;
        }
        const QList<QByteArray> requestParts = lines.first().split(' ');
        if (requestParts.size() < 2) {
            sendError(state, 400, QStringLiteral("请求行无效"));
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
        qint64 length = state->headers.value(QStringLiteral("content-length")).toLongLong();
        state->contentLength = length > 0 ? length : 0;
        state->headersParsed = true;
    }

    QString sessionToken(const ConnectionPtr& state) const {
        const QString cookie = state->headers.value(QStringLiteral("cookie"));
        for (const QString& part : cookie.split(QLatin1Char(';'))) {
            const QString pair = part.trimmed();
            const int equals = pair.indexOf(QLatin1Char('='));
            if (equals > 0 && pair.left(equals) == QLatin1String("sp_admin_session")) {
                return pair.mid(equals + 1).trimmed();
            }
        }
        const QString authorization = state->headers.value(QStringLiteral("authorization"));
        if (authorization.startsWith(QLatin1String("Bearer "), Qt::CaseInsensitive)) {
            return authorization.mid(7).trimmed();
        }
        return QString();
    }

    bool isAuthenticated(const ConnectionPtr& state) const {
        const QString token = sessionToken(state);
        if (token.isEmpty()) {
            return false;
        }
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        const auto it = sessions_.constFind(token);
        return it != sessions_.constEnd() &&
               it->expiresMs > QDateTime::currentMSecsSinceEpoch();
    }

    QString issueSession(const std::string& account, const std::string& password) {
        const QString token = QString::fromLatin1(QUuid::createUuid().toRfc4122().toHex());
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        QStringList expired;
        for (auto it = sessions_.constBegin(); it != sessions_.constEnd(); ++it) {
            if (it->expiresMs <= now) {
                expired.append(it.key());
            }
        }
        for (const QString& key : expired) {
            sessions_.remove(key);
        }
        Session session;
        session.expiresMs = now + kSessionLifetimeMs;
        session.superAccount = account;
        session.superPassword = password;
        sessions_.insert(token, session);
        return token;
    }

    void invalidateSession(const ConnectionPtr& state) {
        const QString token = sessionToken(state);
        if (token.isEmpty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        sessions_.remove(token);
    }

    // Super-admin credentials are kept only in this process (keyed by session
    // token) and are never serialized to the browser. Plaintext credentials in
    // memory remain a risk: keep the default loopback binding, put TLS in front
    // of this service, and do not expose the port to untrusted networks.
    bool credentialsFor(const ConnectionPtr& state,
                        std::string* account,
                        std::string* password) const {
        const QString token = sessionToken(state);
        if (token.isEmpty()) {
            return false;
        }
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        const auto it = sessions_.constFind(token);
        if (it == sessions_.constEnd() ||
            it->expiresMs <= QDateTime::currentMSecsSinceEpoch()) {
            return false;
        }
        *account = it->superAccount;
        *password = it->superPassword;
        return true;
    }

    QJsonObject parseBody(const ConnectionPtr& state, QString* error) const {
        QJsonParseError parseError;
        const QJsonDocument document =
            QJsonDocument::fromJson(state->requestBody, &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            *error = QStringLiteral("JSON 请求体无效");
            return {};
        }
        return document.object();
    }

    void sendResultError(const ConnectionPtr& state,
                         const Result& result,
                         int status,
                         const QStringList& secrets = {}) const {
        QString message = QString::fromStdString(result.message);
        for (const QString& secret : secrets) {
            if (!secret.isEmpty()) {
                message.replace(secret, QStringLiteral("***"));
            }
        }
        if (message.isEmpty()) {
            message = QStringLiteral("操作失败");
        }
        sendError(state, status, message);
    }

    static QStringList readTailLines(const QString& path, int maxLines) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            return {};
        }
        constexpr qint64 kMaxReadBytes = 4 * 1024 * 1024;
        if (file.size() > kMaxReadBytes) {
            file.seek(file.size() - kMaxReadBytes);
        }
        QStringList lines = QString::fromUtf8(file.readAll())
                                .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        if (lines.size() > maxLines) {
            lines = lines.mid(lines.size() - maxLines);
        }
        return lines;
    }

    QJsonObject supervisorState() const {
        QJsonObject empty{{QStringLiteral("available"), false}};
        if (options_.supervisorBin.isEmpty() || options_.supervisorConfig.isEmpty()) {
            return empty;
        }
        QProcess process;
        process.setProgram(options_.supervisorBin);
        process.setArguments({QStringLiteral("status"),
                              QStringLiteral("--config"), options_.supervisorConfig});
        process.start();
        if (!process.waitForFinished(2500)) {
            process.kill();
            process.waitForFinished(500);
            return empty;
        }
        const QByteArray output = process.readAllStandardOutput().trimmed();
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(output, &parseError);
        if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
            empty.insert(QStringLiteral("error"), QString::fromUtf8(output.left(200)));
            return empty;
        }
        QJsonObject result = doc.object();
        result.insert(QStringLiteral("available"), true);
        return result;
    }

    QJsonObject processAction(const QString& action, const QString& name) const {
        static const QStringList kAllowedActions = {
            QStringLiteral("start"), QStringLiteral("shutdown"),
            QStringLiteral("stop"), QStringLiteral("kill"),
            QStringLiteral("restart")};
        if (!kAllowedActions.contains(action)) {
            return QJsonObject{{QStringLiteral("ok"), false},
                               {QStringLiteral("error"), QStringLiteral("不支持的操作")}};
        }
        if (name.isEmpty() || name.size() > 96) {
            return QJsonObject{{QStringLiteral("ok"), false},
                               {QStringLiteral("error"), QStringLiteral("进程名无效")}};
        }
        for (const QChar ch : name) {
            if (!ch.isLetterOrNumber() && ch != QLatin1Char('_') &&
                ch != QLatin1Char('.') && ch != QLatin1Char('-')) {
                return QJsonObject{{QStringLiteral("ok"), false},
                                   {QStringLiteral("error"), QStringLiteral("进程名无效")}};
            }
        }
        if (options_.supervisorBin.isEmpty()) {
            return QJsonObject{{QStringLiteral("ok"), false},
                               {QStringLiteral("error"), QStringLiteral("未配置守护进程")}};
        }
        QProcess process;
        process.setProgram(options_.supervisorBin);
        QStringList args{action, name};
        if (!options_.supervisorConfig.isEmpty()) {
            args << QStringLiteral("--config") << options_.supervisorConfig;
        }
        process.setArguments(args);
        process.start();
        if (!process.waitForFinished(4000)) {
            process.kill();
            process.waitForFinished(300);
            return QJsonObject{{QStringLiteral("ok"), false},
                               {QStringLiteral("error"), QStringLiteral("守护进程响应超时")}};
        }
        const QByteArray output = process.readAllStandardOutput().trimmed();
        const QByteArray errorOutput = process.readAllStandardError().trimmed();
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(output, &parseError);
        const bool ok = parseError.error == QJsonParseError::NoError &&
                        doc.isObject() && doc.object().value(QStringLiteral("ok")).toBool();
        QString message = QString::fromUtf8(errorOutput);
        if (message.isEmpty() && doc.isObject()) {
            message = doc.object().value(QStringLiteral("error")).toString();
        }
        if (message.isEmpty()) {
            message = QString::fromUtf8(output);
        }
        return QJsonObject{{QStringLiteral("ok"), ok},
                           {QStringLiteral("action"), action},
                           {QStringLiteral("process"), name},
                           {QStringLiteral("message"), message.left(300)}};
    }

    QJsonArray recentLogs(int limit) const {
        QJsonArray logs;
        const QStringList sources = {
            QStringLiteral("access-server.out.log"),
            QStringLiteral("access-server.err.log"),
            QStringLiteral("access-server-web.out.log"),
            QStringLiteral("access-server-web.err.log"),
        };
        for (const QString& name : sources) {
            const QString object = name.left(name.lastIndexOf(QLatin1Char('.')));
            for (const QString& line : readTailLines(QDir(options_.logDir).filePath(name), limit)) {
                QJsonObject entry = sc::logging::normalizeLogLine(
                    line, QStringLiteral("接入服务器"), object);
                entry.insert(QStringLiteral("source"), name);
                entry.insert(QStringLiteral("line"), line.trimmed());
                logs.append(entry);
            }
        }
        return logs;
    }

    void handleRequest(const ConnectionPtr& state) {
        const QUrl url(state->target);
        const QString path = url.path();
        const QUrlQuery query(url);
        const QString method = state->method;

        if (method == QLatin1String("OPTIONS")) {
            sendBytes(state, 204, QStringLiteral("text/plain; charset=utf-8"),
                      QByteArray(),
                      QByteArrayLiteral(
                          "Access-Control-Allow-Origin: *\r\n"
                          "Access-Control-Allow-Methods: GET, OPTIONS\r\n"
                          "Access-Control-Allow-Headers: Content-Type\r\n"));
            return;
        }

        // 第一个页面（客户端连接监控）与 /api/clients 无需登录即可查看；
        // 只有进入「SharePanel 超级管理员控制台」时才需要超级管理员账号密码。
        if (method == QLatin1String("GET") &&
            (path == QLatin1String("/") || path == QLatin1String("/index.html"))) {
            sendHtmlPage(state, options_.htmlPath);
            return;
        }
        if (method == QLatin1String("GET") && path == QLatin1String("/api/clients")) {
            sendJson(state, options_.monitor
                                ? options_.monitor->clientsJson()
                                : QJsonObject{{QStringLiteral("ok"), true},
                                              {QStringLiteral("clients"), QJsonArray()},
                                              {QStringLiteral("onlineCount"), 0}});
            return;
        }
        if (method == QLatin1String("GET") &&
            (path == QLatin1String("/login") || path == QLatin1String("/login.html"))) {
            sendLoginPage(state, QStringLiteral("/super/"));
            return;
        }
        if (method == QLatin1String("GET") && path == QLatin1String("/api/session")) {
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("authenticated"), isAuthenticated(state)},
                                        {QStringLiteral("passwordRequired"), true}});
            return;
        }
        if (method == QLatin1String("POST") && path == QLatin1String("/api/login")) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            const std::string account = body.value(QStringLiteral("account")).toString().toStdString();
            const std::string password = body.value(QStringLiteral("password")).toString().toStdString();
            const Result result = admin_.authenticateSuperAdmin(account, password);
            if (!result.ok()) {
                sendError(state, 401, QStringLiteral("超级管理员账号或密码错误"));
                return;
            }
            const QString token = issueSession(account, password);
            const QByteArray cookie =
                "Set-Cookie: sp_admin_session=" + token.toUtf8() +
                "; Path=/; HttpOnly; SameSite=Lax; Max-Age=43200";
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("authenticated"), true}},
                     200, cookie);
            return;
        }

        // 超级管理员控制台入口与所有管理 API 均需要登录态。
        if (method == QLatin1String("GET") &&
            (path == QLatin1String("/super") ||
             path == QLatin1String("/super/") ||
             path == QLatin1String("/super/index.html") ||
             path == QLatin1String("/super-admin") ||
             path == QLatin1String("/super-admin/"))) {
            if (!isAuthenticated(state)) {
                sendLoginPage(state, QStringLiteral("/super/"));
                return;
            }
            sendHtmlPage(state, superHtmlPath());
            return;
        }

        if (!isAuthenticated(state)) {
            sendError(state, 401, QStringLiteral("请先登录"));
            return;
        }

        if (method == QLatin1String("GET") && path == QLatin1String("/api/state")) {
            std::vector<GroupInfo> groups;
            const Result result = admin_.listGroups(&groups);
            if (!result.ok()) {
                sendResultError(state, result, 500);
                return;
            }
            QJsonArray groupArray;
            for (const auto& group : groups) {
                groupArray.append(groupJson(group));
            }
            sendJson(state, QJsonObject{
                {QStringLiteral("ok"), true},
                {QStringLiteral("displayName"), QStringLiteral("接入服务器")},
                {QStringLiteral("server"), QStringLiteral("接入服务器")},
                {QStringLiteral("identity"), QStringLiteral("access-server")},
                {QStringLiteral("webPort"), options_.webPort},
                {QStringLiteral("databaseDriver"), options_.databaseDriver},
                {QStringLiteral("databasePath"), options_.databasePath},
                {QStringLiteral("groupCount"), static_cast<int>(groups.size())},
                {QStringLiteral("groups"), groupArray},
                {QStringLiteral("onlineClients"),
                 options_.monitor ? options_.monitor->clientsJson()
                                        .value(QStringLiteral("onlineCount")).toInt() : 0},
                {QStringLiteral("supervisor"), supervisorState()},
            });
            return;
        }
        if (method == QLatin1String("GET") && path == QLatin1String("/api/events")) {
            bool limitOk = false;
            int limit = query.queryItemValue(QStringLiteral("limit")).toInt(&limitOk);
            if (!limitOk || limit <= 0) {
                limit = 100;
            }
            if (limit > 500) {
                limit = 500;
            }
            const QString kind = query.queryItemValue(QStringLiteral("kind"));
            sendJson(state, options_.monitor
                                ? options_.monitor->eventsJson(limit, kind.isEmpty()
                                                                          ? QStringLiteral("all")
                                                                          : kind)
                                : QJsonObject{{QStringLiteral("ok"), true},
                                              {QStringLiteral("events"), QJsonArray()},
                                              {QStringLiteral("total"), 0}});
            return;
        }
        if (method == QLatin1String("POST") && path == QLatin1String("/api/process/action")) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            const QJsonObject reply = processAction(
                body.value(QStringLiteral("action")).toString(),
                body.value(QStringLiteral("name")).toString());
            sendJson(state, reply, reply.value(QStringLiteral("ok")).toBool() ? 200 : 400);
            return;
        }
        if (method == QLatin1String("POST") && path == QLatin1String("/api/logout")) {
            invalidateSession(state);
            const QByteArray cookie =
                "Set-Cookie: sp_admin_session=; Path=/; HttpOnly; SameSite=Lax; Max-Age=0";
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true}}, 200, cookie);
            return;
        }
        if (method == QLatin1String("GET") && path == QLatin1String("/api/groups")) {
            std::vector<GroupInfo> groups;
            const Result result = admin_.listGroups(&groups);
            if (!result.ok()) {
                sendResultError(state, result, 500);
                return;
            }
            QJsonArray items;
            for (const auto& group : groups) {
                items.append(groupJson(group));
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("groups"), items}});
            return;
        }
        if (method == QLatin1String("POST") && path == QLatin1String("/api/groups")) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            const QString account = body.value(QStringLiteral("account")).toString().trimmed();
            const QString password = body.value(QStringLiteral("password")).toString();
            const QString displayName = body.value(QStringLiteral("displayName")).toString();
            const int requestedGroupId = body.value(QStringLiteral("groupId")).toInt();
            const std::uint32_t groupId =
                requestedGroupId > 0 ? static_cast<std::uint32_t>(requestedGroupId) : 0;
            const int requestedProgramTypeId =
                body.value(QStringLiteral("programTypeId")).toInt();
            const std::uint32_t programTypeId =
                requestedProgramTypeId > 0
                    ? static_cast<std::uint32_t>(requestedProgramTypeId)
                    : 0;
            if (programTypeId == 0) {
                sendError(state, 400, QStringLiteral("请选择程序类型"));
                return;
            }
            if (account.isEmpty() && displayName.trimmed().isEmpty()) {
                sendError(state, 400, QStringLiteral("分组显示名不能为空"));
                return;
            }
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            GroupInfo created;
            const Result result = admin_.createGroup(
                superAccount, superPassword, account.toStdString(), password.toStdString(),
                displayName.toStdString(), groupId, &created, programTypeId);
            if (!result.ok()) {
                sendResultError(state, result, 400, {password});
                return;
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("group"), groupJson(created)}});
            return;
        }
        if (method == QLatin1String("PUT") && path == QLatin1String("/api/groups")) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            const int requestedGroupId = body.value(QStringLiteral("groupId")).toInt();
            const int requestedProgramTypeId =
                body.value(QStringLiteral("programTypeId")).toInt();
            if (requestedGroupId <= 0) {
                sendError(state, 400, QStringLiteral("缺少 groupId 参数"));
                return;
            }
            const std::uint32_t groupId =
                static_cast<std::uint32_t>(requestedGroupId);
            const std::uint32_t programTypeId =
                requestedProgramTypeId > 0
                    ? static_cast<std::uint32_t>(requestedProgramTypeId)
                    : 0;
            if (programTypeId == 0) {
                sendError(state, 400, QStringLiteral("请选择程序类型"));
                return;
            }
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            const Result result = admin_.setGroupProgramType(
                superAccount, superPassword, groupId, programTypeId);
            if (!result.ok()) {
                sendResultError(state, result, 400);
                return;
            }
            sendJson(state, QJsonObject{
                                {QStringLiteral("ok"), true},
                                {QStringLiteral("groupId"),
                                 static_cast<qint64>(groupId)},
                                {QStringLiteral("programTypeId"),
                                 static_cast<qint64>(programTypeId)}});
            return;
        }
        if (method == QLatin1String("DELETE") && path == QLatin1String("/api/groups")) {
            const QString account = query.queryItemValue(QStringLiteral("account"),
                                                         QUrl::FullyDecoded).trimmed();
            // groupId is accepted for API symmetry; deleteAdministrator removes
            // an administrator by account, so it is not used for the lookup.
            if (account.isEmpty()) {
                sendError(state, 400, QStringLiteral("缺少 account 参数"));
                return;
            }
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            const Result result = admin_.deleteAdministrator(
                superAccount, superPassword, account.toStdString());
            if (!result.ok()) {
                sendResultError(state, result, 400);
                return;
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true}});
            return;
        }
        if (method == QLatin1String("GET") &&
            path == QLatin1String("/api/roles")) {
            const std::uint32_t groupId = static_cast<std::uint32_t>(
                query.queryItemValue(QStringLiteral("groupId"), QUrl::FullyDecoded).toUInt());
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            std::vector<GroupRoleInfo> roles;
            const Result result = admin_.listRoles(
                superAccount, superPassword, groupId, &roles);
            if (!result.ok()) {
                sendResultError(state, result, 400);
                return;
            }
            QJsonArray items;
            for (const auto& role : roles) {
                items.append(roleJson(role));
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("roles"), items}});
            return;
        }
        if (method == QLatin1String("POST") &&
            path == QLatin1String("/api/roles")) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            const int requestedGroupId = body.value(QStringLiteral("groupId")).toInt();
            const int requestedRoleId = body.value(QStringLiteral("roleId")).toInt();
            const QString name = body.value(QStringLiteral("name")).toString().trimmed();
            if (requestedGroupId <= 0 || requestedRoleId <= 0 || name.isEmpty()) {
                sendError(state, 400, QStringLiteral("分组、角色 ID 和角色名称不能为空"));
                return;
            }
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            GroupRoleInfo created;
            const Result result = admin_.createRole(
                superAccount, superPassword,
                static_cast<std::uint32_t>(requestedGroupId),
                static_cast<std::uint32_t>(requestedRoleId),
                name.toStdString(), &created);
            if (!result.ok()) {
                sendResultError(state, result, 400);
                return;
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("role"), roleJson(created)}});
            return;
        }
        if (method == QLatin1String("DELETE") &&
            path == QLatin1String("/api/roles")) {
            const std::uint32_t groupId = static_cast<std::uint32_t>(
                query.queryItemValue(QStringLiteral("groupId"), QUrl::FullyDecoded).toUInt());
            const std::uint32_t roleId = static_cast<std::uint32_t>(
                query.queryItemValue(QStringLiteral("roleId"), QUrl::FullyDecoded).toUInt());
            if (groupId == 0 || roleId == 0) {
                sendError(state, 400, QStringLiteral("缺少 groupId 或 roleId 参数"));
                return;
            }
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            const Result result = admin_.deleteRole(
                superAccount, superPassword, groupId, roleId);
            if (!result.ok()) {
                sendResultError(state, result, 400);
                return;
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true}});
            return;
        }
        if (method == QLatin1String("GET") &&
            path == QLatin1String("/api/program-types")) {
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            std::vector<ProgramTypeInfo> programTypes;
            const Result result = admin_.listProgramTypes(
                superAccount, superPassword, &programTypes);
            if (!result.ok()) {
                sendResultError(state, result, 400);
                return;
            }
            QJsonArray items;
            for (const auto& programType : programTypes) {
                items.append(programTypeJson(programType));
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("programTypes"), items}});
            return;
        }
        if (method == QLatin1String("POST") &&
            path == QLatin1String("/api/program-types")) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            const QString name = body.value(QStringLiteral("name")).toString().trimmed();
            if (name.isEmpty()) {
                sendError(state, 400, QStringLiteral("程序类型名称不能为空"));
                return;
            }
            QString attributes;
            const QJsonValue attributesValue = body.value(QStringLiteral("attributes"));
            if (attributesValue.isObject()) {
                attributes = QString::fromUtf8(
                    QJsonDocument(attributesValue.toObject()).toJson(QJsonDocument::Compact));
            } else if (attributesValue.isString()) {
                attributes = attributesValue.toString().trimmed();
            } else if (!attributesValue.isUndefined() && !attributesValue.isNull()) {
                sendError(state, 400, QStringLiteral("attributes 必须是字符串或对象"));
                return;
            }
            const int requestedId = body.value(QStringLiteral("id")).toInt();
            const std::uint32_t requestedProgramTypeId =
                requestedId > 0 ? static_cast<std::uint32_t>(requestedId) : 0;
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            ProgramTypeInfo created;
            const Result result = admin_.createProgramType(
                superAccount, superPassword, name.toStdString(),
                attributes.toStdString(), requestedProgramTypeId, &created);
            if (!result.ok()) {
                sendResultError(state, result, 400);
                return;
            }
            sendJson(state, QJsonObject{
                                {QStringLiteral("ok"), true},
                                {QStringLiteral("programType"),
                                 programTypeJson(created)}});
            return;
        }
        if (method == QLatin1String("DELETE") &&
            path == QLatin1String("/api/program-types")) {
            const std::uint32_t id = static_cast<std::uint32_t>(
                query.queryItemValue(QStringLiteral("id"), QUrl::FullyDecoded).toUInt());
            if (id == 0) {
                sendError(state, 400, QStringLiteral("缺少 id 参数"));
                return;
            }
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            const Result result = admin_.deleteProgramType(
                superAccount, superPassword, id);
            if (!result.ok()) {
                sendResultError(state, result, 400);
                return;
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true}});
            return;
        }
        if (method == QLatin1String("GET") &&
            path == QLatin1String("/api/client-accounts")) {
            const std::uint32_t groupId = static_cast<std::uint32_t>(
                query.queryItemValue(QStringLiteral("groupId"), QUrl::FullyDecoded).toUInt());
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            std::vector<ClientAccountInfo> accounts;
            const Result result = admin_.listClientAccounts(
                superAccount, superPassword, groupId, &accounts);
            if (!result.ok()) {
                sendResultError(state, result, 400);
                return;
            }
            QJsonArray items;
            for (const auto& account : accounts) {
                items.append(clientAccountJson(account));
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("accounts"), items}});
            return;
        }
        if (method == QLatin1String("POST") &&
            path == QLatin1String("/api/client-accounts")) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            const QString account = body.value(QStringLiteral("account")).toString().trimmed();
            const QString guid = body.value(QStringLiteral("guid")).toString().trimmed();
            const QString displayName = body.value(QStringLiteral("displayName")).toString();
            const QString password = body.value(QStringLiteral("password")).toString();
            const int requestedGroupId = body.value(QStringLiteral("groupId")).toInt();
            const std::uint32_t groupId =
                requestedGroupId > 0 ? static_cast<std::uint32_t>(requestedGroupId) : 0;
            const int requestedProgramTypeId =
                body.value(QStringLiteral("programTypeId")).toInt();
            const std::uint32_t programTypeId =
                requestedProgramTypeId > 0
                    ? static_cast<std::uint32_t>(requestedProgramTypeId)
                    : 0;
            const bool primary = body.value(QStringLiteral("primary")).toBool(false);
            const int requestedRoleId = body.value(QStringLiteral("roleId")).toInt();
            const std::uint32_t roleId = requestedRoleId > 0
                                             ? static_cast<std::uint32_t>(requestedRoleId)
                                             : 0;
            if (account.isEmpty() || guid.isEmpty() || password.isEmpty() || groupId == 0) {
                sendError(state, 400, QStringLiteral("账号、guid、密码和所属分组不能为空"));
                return;
            }
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            ClientAccountInfo created;
            const Result result = admin_.createClientAccount(
                superAccount, superPassword, account.toStdString(), guid.toStdString(),
                groupId, password.toStdString(), displayName.toStdString(), &created,
                programTypeId, primary, roleId);
            if (!result.ok()) {
                sendResultError(state, result, 400, {password});
                return;
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("account"), clientAccountJson(created)}});
            return;
        }
        if (method == QLatin1String("DELETE") &&
            path == QLatin1String("/api/client-accounts")) {
            const QString account = query.queryItemValue(QStringLiteral("account"),
                                                         QUrl::FullyDecoded).trimmed();
            const std::uint32_t groupId = static_cast<std::uint32_t>(
                query.queryItemValue(QStringLiteral("groupId"), QUrl::FullyDecoded).toUInt());
            if (account.isEmpty()) {
                sendError(state, 400, QStringLiteral("缺少 account 参数"));
                return;
            }
            std::string superAccount;
            std::string superPassword;
            if (!credentialsFor(state, &superAccount, &superPassword)) {
                sendError(state, 401, QStringLiteral("请先登录"));
                return;
            }
            const Result result = admin_.deleteClientAccount(
                superAccount, superPassword, groupId, account.toStdString());
            if (!result.ok()) {
                sendResultError(state, result, 400);
                return;
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true}});
            return;
        }
        sendError(state, 404, QStringLiteral("未找到该接口"));
    }

    void sendLoginPage(const ConnectionPtr& state,
                       const QString& nextPath = QStringLiteral("/super/")) const {
        const QByteArray html = R"html(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>超级管理员登录</title>
<style>
:root{color-scheme:dark}body{margin:0;min-height:100vh;display:grid;place-items:center;background:#0f141a;color:#dde3e8;font:14px/1.5 system-ui,sans-serif}
.card{width:min(420px,92vw);background:#161d25;border:1px solid #232c37;border-radius:12px;padding:28px;box-shadow:0 16px 48px #0008}
h1{margin:0 0 6px;font-size:20px}p.meta{margin:0 0 22px;color:#7a8894}
label{display:block;margin:0 0 6px;color:#9fb0bd}input{width:100%;box-sizing:border-box;padding:10px 12px;border:1px solid #2b3948;border-radius:6px;background:#0f151c;color:#dde3e8;outline:none}
input:focus{border-color:#3b82f6}button{margin-top:18px;width:100%;padding:10px;border:0;border-radius:6px;background:#3b82f6;color:#fff;font-weight:600;cursor:pointer}
button:disabled{opacity:.6;cursor:wait}#error{margin-top:12px;color:#ff8b8b;min-height:20px}
</style></head><body><div class="card">
<h1>SharePanel 超级管理员控制台</h1><p class="meta">默认超级管理员：admin / admin</p>
<p class="meta"><a href="/" style="color:#60a5fa;text-decoration:none">返回客户端连接监控（免登录）</a></p>
<form id="form">
<label for="account">账号</label><input id="account" name="account" type="text" autocomplete="username" required autofocus>
<label for="password" style="margin-top:12px">密码</label><input id="password" name="password" type="password" autocomplete="current-password" required>
<button id="submit" type="submit">登录</button><div id="error"></div></form></div>
<script>
document.getElementById('form').addEventListener('submit',function(ev){
  ev.preventDefault();
  var btn=document.getElementById('submit'),err=document.getElementById('error');
  btn.disabled=true;err.textContent='';
  fetch('/api/login',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({account:document.getElementById('account').value,password:document.getElementById('password').value})})
    .then(function(r){return r.json().then(function(j){return {status:r.status,body:j};});})
    .then(function(x){if(x.status===200&&x.body.ok){location.replace(__NEXT_PATH__);return;}err.textContent=x.body.error||('登录失败：HTTP '+x.status);btn.disabled=false;})
    .catch(function(e){err.textContent='网络错误：'+e.message;btn.disabled=false;});
});
</script></body></html>)html";
        QByteArray page(html);
        page.replace("__NEXT_PATH__",
                     QJsonDocument::fromVariant(nextPath)
                         .toJson(QJsonDocument::Compact));
        sendBytes(state, 200, QStringLiteral("text/html; charset=utf-8"), page);
    }

    QString superHtmlPath() const {
        return options_.superHtmlPath.isEmpty()
                   ? QDir(QFileInfo(options_.htmlPath).absolutePath())
                         .filePath(QStringLiteral("super_admin_console.html"))
                   : options_.superHtmlPath;
    }

    void sendHtmlPage(const ConnectionPtr& state, const QString& path) const {
        QFile file(path);
        QByteArray html;
        if (!file.open(QIODevice::ReadOnly) || (html = file.readAll()).isEmpty()) {
            html = "<!doctype html><meta charset=\"utf-8\"><title>SharePanel</title>"
                   "<h1>管理页面不存在</h1><p>Expected file: " +
                   path.toUtf8() + "</p>";
        }
        sendBytes(state, 200, QStringLiteral("text/html; charset=utf-8"), html);
    }

    void sendJson(const ConnectionPtr& state,
                  const QJsonObject& object,
                  int status = 200,
                  const QByteArray& extraHeaders = QByteArray()) const {
        const QByteArray body = QJsonDocument(object).toJson(QJsonDocument::Compact);
        sendBytes(state, status, QStringLiteral("application/json; charset=utf-8"),
                  body, extraHeaders);
    }

    void sendError(const ConnectionPtr& state, int status, const QString& message) const {
        sendJson(state, QJsonObject{{QStringLiteral("ok"), false},
                                    {QStringLiteral("error"), message}}, status);
    }

    void sendBytes(const ConnectionPtr& state,
                   int status,
                   const QString& contentType,
                   const QByteArray& body,
                   const QByteArray& extraHeaders = QByteArray()) const {
        if (state->finished) {
            return;
        }
        QByteArray allHeaders = extraHeaders;
        // 免登录的 /api/clients 供文件服务器房间分发页按 GUID 关联终端 IP/MAC/连接时间。
        if (state->target.startsWith(QStringLiteral("/api/clients"))) {
            allHeaders += "Access-Control-Allow-Origin: *\r\n";
        }
        if (state->detached) {
            state->responseStatus = status;
            state->responseContentType = contentType.toUtf8();
            state->responseBody = body;
            state->responseExtraHeaders = allHeaders;
            state->finished = true;
            return;
        }
        QByteArray header = "HTTP/1.1 " + QByteArray::number(status) + " ";
        header += status == 200 ? "OK" : status == 400 ? "Bad Request"
                  : status == 401 ? "Unauthorized" : status == 404 ? "Not Found"
                  : status == 413 ? "Payload Too Large" : status == 431
                                                              ? "Request Header Fields Too Large"
                                                              : "Internal Server Error";
        header += "\r\nContent-Type: " + contentType.toUtf8() + "\r\n";
        header += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
        header += "Cache-Control: no-store\r\n";
        header += "X-Content-Type-Options: nosniff\r\n";
        header += "Referrer-Policy: no-referrer\r\n";
        if (!allHeaders.isEmpty()) {
            header += allHeaders;
            if (!allHeaders.endsWith("\r\n")) {
                header += "\r\n";
            }
        }
        header += "Connection: close\r\n\r\n";
        state->socket->write(header + body);
        state->socket->flush();
        state->socket->disconnectFromHost();
        state->finished = true;
    }

    GroupAdminHandle admin_;
    Options options_;
    QHash<QTcpSocket*, ConnectionPtr> connections_;
    mutable QHash<QString, Session> sessions_;
    mutable std::mutex sessionsMutex_;
};

} // namespace spadmin
