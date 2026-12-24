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

namespace {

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
    bool headersParsed = false;
    bool finished = false;
    qint64 contentLength = 0;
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

    QPair<std::string, std::string> sessionCredentials(const ConnectionPtr& state) const {
        const QString token = sessionToken(state);
        if (token.isEmpty()) {
            return {};
        }
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        const auto it = sessions_.constFind(token);
        if (it == sessions_.constEnd() ||
            it->expiresMs <= QDateTime::currentMSecsSinceEpoch()) {
            return {};
        }
        return {it->superAccount, it->superPassword};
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

        if (method == QLatin1String("GET") &&
            (path == QLatin1String("/login") || path == QLatin1String("/login.html"))) {
            sendLoginPage(state);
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
        if (method == QLatin1String("GET") && path == QLatin1String("/api/logs")) {
            bool limitOk = false;
            int limit = query.queryItemValue(QStringLiteral("limit")).toInt(&limitOk);
            if (!limitOk || limit <= 0) {
                limit = 100;
            }
            if (limit > 500) {
                limit = 500;
            }
            sendJson(state, QJsonObject{
                {QStringLiteral("ok"), true},
                {QStringLiteral("format"), QStringLiteral("unified-log-v1")},
                {QStringLiteral("logDir"), options_.logDir},
                {QStringLiteral("logs"), recentLogs(limit)},
            });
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
        if (method == QLatin1String("GET") && path == QLatin1String("/api/links")) {
            const auto credentials = sessionCredentials(state);
            sendJson(state, options_.monitor
                                ? options_.monitor->linksJson(
                                      state->headers.value(QStringLiteral("host")),
                                      QString::fromStdString(credentials.first),
                                      QString::fromStdString(credentials.second))
                                : QJsonObject{{QStringLiteral("ok"), true},
                                              {QStringLiteral("servers"), QJsonArray()}});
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
        if (method == QLatin1String("GET") &&
            (path == QLatin1String("/") || path == QLatin1String("/index.html"))) {
            sendHtmlPage(state);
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

    void sendLoginPage(const ConnectionPtr& state) const {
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
    .then(function(x){if(x.status===200&&x.body.ok){location.replace('/');return;}err.textContent=x.body.error||('登录失败：HTTP '+x.status);btn.disabled=false;})
    .catch(function(e){err.textContent='网络错误：'+e.message;btn.disabled=false;});
});
</script></body></html>)html";
        sendBytes(state, 200, QStringLiteral("text/html; charset=utf-8"), html);
    }

    void sendHtmlPage(const ConnectionPtr& state) const {
        QFile file(options_.htmlPath);
        QByteArray html;
        if (!file.open(QIODevice::ReadOnly) || (html = file.readAll()).isEmpty()) {
            html = "<!doctype html><meta charset=\"utf-8\"><title>SharePanel</title>"
                   "<h1>管理页面不存在</h1><p>Expected file: " +
                   options_.htmlPath.toUtf8() + "</p>";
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
        if (!extraHeaders.isEmpty()) {
            header += extraHeaders;
            if (!extraHeaders.endsWith("\r\n")) {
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

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-admin-web"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("SharePanel super administrator web console"));
    parser.addHelpOption();
    const QCommandLineOption dbOption(
        QStringLiteral("db"), QStringLiteral("SQLite database path"), QStringLiteral("path"),
        envString("SHAREPANEL_ADMIN_DB", QStringLiteral("./admin-groups.sqlite3")));
    const QCommandLineOption dbDriverOption(
        QStringLiteral("db-driver"),
        QStringLiteral("Group database driver: sqlite or postgres"),
        QStringLiteral("driver"),
        envString("SHAREPANEL_ADMIN_DB_DRIVER",
                  envString("SHAREPANEL_DB_DRIVER", QStringLiteral("sqlite"))));
    const QCommandLineOption pgHostOption(
        QStringLiteral("pg-host"), QStringLiteral("PostgreSQL host"), QStringLiteral("host"),
        envString("SHAREPANEL_PG_HOST", QStringLiteral("127.0.0.1")));
    const QCommandLineOption pgPortOption(
        QStringLiteral("pg-port"), QStringLiteral("PostgreSQL port"), QStringLiteral("port"),
        QString::number(envPort("SHAREPANEL_PG_PORT", 5432)));
    const QCommandLineOption pgDbOption(
        QStringLiteral("pg-db"), QStringLiteral("PostgreSQL database name"), QStringLiteral("name"),
        envString("SHAREPANEL_PG_DATABASE", QStringLiteral("sharepanel")));
    const QCommandLineOption pgUserOption(
        QStringLiteral("pg-user"), QStringLiteral("PostgreSQL user"), QStringLiteral("user"),
        envString("SHAREPANEL_PG_USER", QStringLiteral("postgres")));
    const QCommandLineOption pgSslModeOption(
        QStringLiteral("pg-sslmode"), QStringLiteral("PostgreSQL sslmode"),
        QStringLiteral("mode"),
        envString("SHAREPANEL_PG_SSLMODE", QStringLiteral("prefer")));
    const QCommandLineOption pgPoolSizeOption(
        QStringLiteral("pg-pool-size"), QStringLiteral("PostgreSQL connection pool size"),
        QStringLiteral("count"),
        QString::number(envUInt("SHAREPANEL_PG_POOL_SIZE", 8)));
    const QCommandLineOption pgConnectTimeoutOption(
        QStringLiteral("pg-connect-timeout-ms"),
        QStringLiteral("PostgreSQL connection timeout in milliseconds"),
        QStringLiteral("ms"),
        QString::number(envUInt("SHAREPANEL_PG_CONNECT_TIMEOUT_MS", 5000)));
    const QCommandLineOption hostOption(
        QStringLiteral("host"), QStringLiteral("HTTP bind address"), QStringLiteral("host"),
        envString("SHAREPANEL_ADMIN_HOST", QStringLiteral("127.0.0.1")));
    const QCommandLineOption portOption(
        QStringLiteral("port"), QStringLiteral("HTTP port"), QStringLiteral("port"),
        QString::number(envPort("SHAREPANEL_ADMIN_HTTP_PORT", 19090)));
    const QCommandLineOption htmlOption(
        QStringLiteral("html"), QStringLiteral("Console HTML path"), QStringLiteral("path"),
        envString("SHAREPANEL_ADMIN_HTML",
                  QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("admin_console.html"))));
    const QString defaultSupervisorBin =
        QFileInfo::exists(QStringLiteral("/home/xong/SHarePanelSupervisor/build-linux/sharepanel-supervisor"))
            ? QStringLiteral("/home/xong/SHarePanelSupervisor/build-linux/sharepanel-supervisor")
            : QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("sharepanel-supervisor"));
    const QString defaultSupervisorConfig =
        QFileInfo::exists(QStringLiteral("/home/xong/SHarePanelSupervisor/config/sharepanel-supervisor.json"))
            ? QStringLiteral("/home/xong/SHarePanelSupervisor/config/sharepanel-supervisor.json")
            : QDir(QDir::homePath()).filePath(QStringLiteral("logs/supervisor/config.json"));
    const QCommandLineOption supervisorBinOption(
        QStringLiteral("supervisor-bin"), QStringLiteral("Supervisor executable path"),
        QStringLiteral("path"), envString("SHAREPANEL_SUPERVISOR_BIN", defaultSupervisorBin));
    const QCommandLineOption supervisorConfigOption(
        QStringLiteral("supervisor-config"), QStringLiteral("Supervisor config path"),
        QStringLiteral("path"), envString("SHAREPANEL_SUPERVISOR_CONFIG", defaultSupervisorConfig));
    const QCommandLineOption logDirOption(
        QStringLiteral("log-dir"), QStringLiteral("Supervisor log directory"),
        QStringLiteral("path"),
        envString("SHAREPANEL_SUPERVISOR_LOG_DIR",
                  QDir(QDir::homePath()).filePath(QStringLiteral("logs/supervisor"))));
    const QCommandLineOption linksOption(
        QStringLiteral("links"), QStringLiteral("Server links JSON override path"),
        QStringLiteral("path"), envString("SHAREPANEL_ACCESS_LINKS", QString()));
    const QCommandLineOption linkHostOption(
        QStringLiteral("link-host"), QStringLiteral("Host used in generated server links"),
        QStringLiteral("host"), envString("SHAREPANEL_ACCESS_LINK_HOST", QString()));
    parser.addOption(dbOption);
    parser.addOption(dbDriverOption);
    parser.addOption(pgHostOption);
    parser.addOption(pgPortOption);
    parser.addOption(pgDbOption);
    parser.addOption(pgUserOption);
    parser.addOption(pgSslModeOption);
    parser.addOption(pgPoolSizeOption);
    parser.addOption(pgConnectTimeoutOption);
    parser.addOption(hostOption);
    parser.addOption(portOption);
    parser.addOption(htmlOption);
    parser.addOption(supervisorBinOption);
    parser.addOption(supervisorConfigOption);
    parser.addOption(logDirOption);
    parser.addOption(linksOption);
    parser.addOption(linkHostOption);
    parser.process(app);

    const QString databasePath = parser.value(dbOption);
    const QString host = parser.value(hostOption);
    const QString htmlPath = parser.value(htmlOption);
    bool portOk = false;
    const quint16 port = static_cast<quint16>(parser.value(portOption).toUInt(&portOk));
    if (!portOk || port == 0) {
        std::cerr << "invalid HTTP port: " << parser.value(portOption).toStdString() << std::endl;
        return 1;
    }

    GroupServerOptions groupOptions;
    groupOptions.enabled = true;
    groupOptions.autoAssignGroupId = true;
    groupOptions.databasePath = databasePath.toStdString();
    groupOptions.databaseDriver =
        parser.value(dbDriverOption).trimmed().toLower().toStdString();
    PostgresStoreOptions& pg = groupOptions.postgres;
    pg.host = parser.value(pgHostOption).toStdString();
    bool pgPortOk = false;
    const uint pgPort = parser.value(pgPortOption).toUInt(&pgPortOk);
    if (pgPortOk && pgPort > 0 && pgPort <= 65535) {
        pg.port = static_cast<std::uint16_t>(pgPort);
    }
    pg.databaseName = parser.value(pgDbOption).toStdString();
    pg.user = parser.value(pgUserOption).toStdString();
    pg.password = envFirst({"SHAREPANEL_DB_PASSWORD",
                            "SHAREPANEL_PG_PASSWORD",
                            "PGPASSWORD"},
                           QString::fromStdString(pg.password))
                      .toStdString();
    pg.sslMode = parser.value(pgSslModeOption).toStdString();
    bool poolOk = false;
    const uint poolSize = parser.value(pgPoolSizeOption).toUInt(&poolOk);
    if (poolOk && poolSize > 0) {
        pg.poolSize = poolSize;
    }
    bool timeoutOk = false;
    const uint timeoutMs = parser.value(pgConnectTimeoutOption).toUInt(&timeoutOk);
    if (timeoutOk && timeoutMs > 0) {
        pg.connectTimeoutMs = timeoutMs;
    }

    GroupAdminHandle admin;
    sdk::Result result = SharePanelServerSdk::openGroupDatabase(groupOptions, &admin);
    if (!result.ok()) {
        std::cerr << "open group database failed: " << result.message << std::endl;
        return 2;
    }

    AdminWebServer::Options webOptions;
    webOptions.htmlPath = htmlPath;
    webOptions.supervisorBin = parser.value(supervisorBinOption);
    webOptions.supervisorConfig = parser.value(supervisorConfigOption);
    webOptions.logDir = parser.value(logDirOption);
    webOptions.databaseDriver = groupOptions.databaseDriver.c_str();
    webOptions.databasePath =
        (webOptions.databaseDriver == QLatin1String("postgres") ||
         webOptions.databaseDriver == QLatin1String("postgresql") ||
         webOptions.databaseDriver == QLatin1String("pgsql") ||
         webOptions.databaseDriver == QLatin1String("psql") ||
         webOptions.databaseDriver == QLatin1String("qpsql"))
            ? QStringLiteral("%1:%2/%3").arg(pg.host.c_str())
                  .arg(pg.port).arg(pg.databaseName.c_str())
            : databasePath;
    webOptions.webPort = port;

    AccessConsoleMonitor::Options monitorOptions;
    monitorOptions.logDir = webOptions.logDir;
    monitorOptions.linksPath = parser.value(linksOption);
    monitorOptions.supervisorBin = webOptions.supervisorBin;
    monitorOptions.supervisorConfig = webOptions.supervisorConfig;
    monitorOptions.linkHost = parser.value(linkHostOption);
    AccessConsoleMonitor monitor(admin, monitorOptions);
    monitor.start();
    webOptions.monitor = &monitor;

    AdminWebServer server(admin, webOptions);
    if (!server.listen(QHostAddress(host), port)) {
        std::cerr << "start admin web server failed" << std::endl;
        return 3;
    }

    const QString displayHost = (host.isEmpty() || host == QLatin1String("0.0.0.0") ||
                                 host == QLatin1String("::"))
                                    ? QStringLiteral("127.0.0.1")
                                    : host;
    std::cout << "SharePanel super admin web console" << std::endl;
    std::cout << "listening on " << host.toStdString() << ":" << port << std::endl;
    std::cout << "open http://" << displayHost.toStdString() << ":" << port << "/" << std::endl;
    std::cout << "database: driver=" << groupOptions.databaseDriver << " path="
              << databasePath.toStdString();
    if (groupOptions.databaseDriver == "postgres" ||
        groupOptions.databaseDriver == "postgresql" ||
        groupOptions.databaseDriver == "pgsql" ||
        groupOptions.databaseDriver == "psql" ||
        groupOptions.databaseDriver == "qpsql") {
        std::cout << " pg=" << pg.host << ":" << pg.port << "/" << pg.databaseName
                  << " user=" << pg.user;
    }
    std::cout << std::endl;

    sc::supervisor::SupervisorControl::attach(app);
    return app.exec();
}
