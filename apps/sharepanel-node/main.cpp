#include <QCommandLineParser>
#include <QAbstractSocket>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QList>
#include <QNetworkInterface>
#include <QStandardPaths>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "SharePanel/File/FileTransferService.h"
#include "SharePanel/File/MqttFileBroadcast.h"
#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

using namespace sc;
using namespace sc::sdk;

volatile sig_atomic_t g_stopRequested = 0;

void stopSignalHandler(int) {
    g_stopRequested = 1;
}

void installStopSignalHandlers() {
    std::signal(SIGINT, stopSignalHandler);
    std::signal(SIGTERM, stopSignalHandler);
}

void installStopWatcher(QCoreApplication& app) {
    auto* timer = new QTimer(&app);
    QObject::connect(timer, &QTimer::timeout, &app, [&app]() {
        if (g_stopRequested != 0) {
            app.quit();
        }
    });
    timer->start(250);
}

QString dataDirectory();

QString clientConfigPath() {
    return QDir(dataDirectory()).filePath(QStringLiteral("web-client-config.json"));
}

class ServerConfigController : public QObject {
public:
    using ChangedCallback = std::function<void(const QString&, quint16)>;

    explicit ServerConfigController(QString path, QObject* parent)
        : QObject(parent), path_(std::move(path)) {
        load();
    }

    void setChangedCallback(ChangedCallback callback) {
        callback_ = std::move(callback);
    }

    bool hasConfig() const { return !host_.isEmpty() && port_ != 0; }
    QString host() const { return host_; }
    quint16 port() const { return port_; }

    bool apply(const QString& host, quint16 port) {
        const QString cleanHost = host.trimmed();
        if (cleanHost.isEmpty() || cleanHost.contains(QLatin1Char('/')) ||
            cleanHost.contains(QStringLiteral("://")) || port == 0) {
            return false;
        }
        QJsonObject object;
        object.insert(QStringLiteral("serverHost"), cleanHost);
        object.insert(QStringLiteral("serverPort"), static_cast<int>(port));
        QFile file(path_);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            return false;
        }
        const QByteArray json = QJsonDocument(object).toJson(QJsonDocument::Indented);
        if (file.write(json) != json.size()) {
            return false;
        }
        file.close();
        host_ = cleanHost;
        port_ = port;
        qInfo().noquote() << "server config saved host=" << host_ << "port=" << port_;
        const QString appliedHost = host_;
        const quint16 appliedPort = port_;
        QTimer::singleShot(0, this, [this, appliedHost, appliedPort]() {
            if (callback_) {
                callback_(appliedHost, appliedPort);
            }
        });
        return true;
    }

private:
    void load() {
        QFile file(path_);
        if (!file.open(QIODevice::ReadOnly)) {
            return;
        }
        QJsonParseError error;
        const auto doc = QJsonDocument::fromJson(file.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !doc.isObject()) {
            return;
        }
        const auto object = doc.object();
        const QString host = object.value(QStringLiteral("serverHost")).toString().trimmed();
        const int port = object.value(QStringLiteral("serverPort")).toInt();
        if (!host.isEmpty() && port > 0 && port <= 65535) {
            host_ = host;
            port_ = static_cast<quint16>(port);
        }
    }

    QString path_;
    QString host_;
    quint16 port_ = 0;
    ChangedCallback callback_;
};

class HttpProxyLink final : public QObject {
public:
    HttpProxyLink(qintptr descriptor, const QString& host, quint16 port,
                  ServerConfigController* config, const QString& guid,
                  quint16 defaultServerPort, QObject* parent)
        : QObject(parent), config_(config),
          defaultServerPort_(defaultServerPort), upstreamPort_(port) {
        QJsonObject guidObject;
        guidObject.insert(QStringLiteral("guid"), guid);
        configuredGuidJson_ = QJsonDocument(guidObject).toJson(QJsonDocument::Compact);
        configuredGuidJson_.replace("<", "\\u003c");
        configuredGuidJson_.replace(">", "\\u003e");
        configuredGuidJson_.replace("&", "\\u0026");
        downstream_.setSocketDescriptor(descriptor);
        connect(&downstream_, &QTcpSocket::readyRead, this,
                &HttpProxyLink::onDownstreamReady);
        connect(&downstream_, &QTcpSocket::disconnected, this,
                &HttpProxyLink::closeLater);
        connect(&downstream_, &QTcpSocket::errorOccurred, this,
                [this]() { closeLater(); });
        connect(&upstream_, &QTcpSocket::connected, this,
                &HttpProxyLink::onUpstreamConnected);
        connect(&upstream_, &QTcpSocket::readyRead, this,
                &HttpProxyLink::onUpstreamReady);
        connect(&upstream_, &QTcpSocket::disconnected, this,
                &HttpProxyLink::closeLater);
        connect(&upstream_, &QTcpSocket::errorOccurred, this,
                [this]() { closeLater(); });
        upstream_.connectToHost(host, upstreamPort_);
    }

private:
    void onDownstreamReady() {
        if (localHandled_) {
            return;
        }
        requestBuffer_ += downstream_.readAll();
        if (!headersDone_) {
            const int headerEnd = requestBuffer_.indexOf("\r\n\r\n");
            if (headerEnd < 0) {
                if (requestBuffer_.size() > 64 * 1024) {
                    closeLater();
                }
                return;
            }
            headersDone_ = true;
            headerLength_ = headerEnd + 4;
            const QByteArray header = requestBuffer_.left(headerEnd);
            const int lineEnd = header.indexOf(QByteArrayLiteral("\r\n"));
            const QByteArray firstLine = header.left(lineEnd < 0 ? header.size() : lineEnd);
            const QList<QByteArray> parts = firstLine.split(' ');
            const QByteArray path = parts.size() > 1 ? parts.at(1) : QByteArray();
            if (path == "/api/client-server-config") {
                localConfig_ = true;
            } else if (path == "/login" || path == "/index.html" ||
                       (path == "/" &&
                        upstream_.state() != QAbstractSocket::ConnectedState)) {
                localLogin_ = true;
            }
        }
        if (localConfig_) {
            int contentLength = 0;
            const QByteArray header = requestBuffer_.left(headerLength_ - 4);
            for (QByteArray line : header.split('\n')) {
                if (line.endsWith('\r')) {
                    line.chop(1);
                }
                if (line.toLower().startsWith("content-length:")) {
                    bool ok = false;
                    contentLength = line.mid(15).trimmed().toInt(&ok);
                    if (!ok || contentLength < 0) {
                        contentLength = 0;
                    }
                    break;
                }
            }
            if (requestBuffer_.size() < headerLength_ + contentLength) {
                return;
            }
            handleServerConfig(requestBuffer_.mid(headerLength_, contentLength));
            return;
        }
        if (localLogin_) {
            handleLocalLogin();
            return;
        }
        const QByteArray data = requestBuffer_;
        requestBuffer_.clear();
        if (upstream_.state() == QAbstractSocket::ConnectedState) {
            upstream_.write(data);
        } else {
            pending_ += data;
        }
    }

    void handleServerConfig(const QByteArray& body) {
        QJsonParseError error;
        const auto doc = QJsonDocument::fromJson(body, &error);
        if (error.error != QJsonParseError::NoError || !doc.isObject()) {
            respondLocal(400, QByteArrayLiteral("{\"ok\":false,\"error\":\"invalid json\"}"));
            return;
        }
        const auto object = doc.object();
        const QString host = object.value(QStringLiteral("host")).toString().trimmed();
        const int port = object.value(QStringLiteral("port")).toInt();
        if (host.isEmpty() || port < 1 || port > 65535 || !config_ ||
            !config_->apply(host, static_cast<quint16>(port))) {
            respondLocal(400, QByteArrayLiteral("{\"ok\":false,\"error\":\"invalid host or port\"}"));
            return;
        }
        const QByteArray json = QByteArrayLiteral("{\"ok\":true,\"host\":\"") +
                                host.toUtf8() + QByteArrayLiteral("\",\"port\":") +
                                QByteArray::number(port) + QByteArrayLiteral("}");
        respondLocal(200, json);
    }

    void handleLocalLogin() {
        const QByteArray html =
            QString::fromUtf8(R"html(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>SharePanel 登录</title>
<style>
:root{color-scheme:dark}body{margin:0;min-height:100vh;display:grid;place-items:center;background:#0f141a;color:#dde3e8;font:14px/1.5 system-ui,sans-serif}
.card{width:min(420px,92vw);background:#161d25;border:1px solid #232c37;border-radius:12px;padding:28px;box-shadow:0 16px 48px #0008}
h1{margin:0 0 6px;font-size:20px}p.meta{margin:0 0 22px;color:#7a8894}p.hint{margin:6px 0 12px;color:#7a8894;font-size:12px}
label{display:block;margin:0 0 6px;color:#9fb0bd}input{width:100%;box-sizing:border-box;padding:10px 12px;border:1px solid #2b3948;border-radius:6px;background:#0f151c;color:#dde3e8;outline:none}
.opt-toggle{display:flex;align-items:center;gap:8px;margin:14px 0 8px;font-size:12px;cursor:pointer}
.opt-toggle input{width:auto;accent-color:#3b82f6}
.opt-box{border-left:2px solid #2b3948;padding-left:12px;margin-bottom:12px}
.opt-box[hidden]{display:none}
input:focus{border-color:#3b82f6}button{margin-top:18px;width:100%;padding:10px;border:0;border-radius:6px;background:#3b82f6;color:#fff;font-weight:600;cursor:pointer}
button:disabled{opacity:.6;cursor:wait}#error{margin-top:12px;color:#ff8b8b;min-height:20px}
</style></head><body><div class="card">
<h1>SharePanel 文件传输控制台</h1><p class="meta">登录前可配置要连接的服务器地址和端口。</p>
<form id="form">
<label for="account">账号</label><input id="account" name="account" autocomplete="username" required autofocus>
<label for="password">密码</label><input id="password" name="password" type="password" autocomplete="current-password" required>
<label class="opt-toggle"><input type="checkbox" id="guidToggle">显示 GUID（可选）</label>
<div id="guidBox" class="opt-box" hidden>
<label for="guid">GUID</label><input id="guid" name="guid" autocomplete="off" autocapitalize="off" spellcheck="false">
<p class="hint">留空则使用安装时配置的 GUID。</p>
</div>
<label class="opt-toggle"><input type="checkbox" id="serverToggle" checked>显示服务器地址和端口（可选）</label>
<div id="serverBox" class="opt-box">
<label for="serverHost">服务器地址</label><input id="serverHost" name="serverHost" autocomplete="off" autocapitalize="off" spellcheck="false">
<label for="serverPort">端口</label><input id="serverPort" name="serverPort" type="number" min="1" max="65535">
<p class="hint">留空则使用当前页面地址和默认端口 %2。</p>
</div>
<button id="submit" type="submit">登录</button><div id="error"></div></form></div>
<script>
var configuredGuid = %1.guid;
var defaultPort = '%2';
var guidToggle = document.getElementById('guidToggle');
var guidBox = document.getElementById('guidBox');
var serverToggle = document.getElementById('serverToggle');
var serverBox = document.getElementById('serverBox');
function syncGuidBox(){ guidBox.hidden = !guidToggle.checked; }
function syncServerBox(){ serverBox.hidden = !serverToggle.checked; }
guidToggle.addEventListener('change', syncGuidBox);
serverToggle.addEventListener('change', syncServerBox);
syncGuidBox(); syncServerBox();
document.getElementById('form').addEventListener('submit',function(ev){
  ev.preventDefault();
  var btn=document.getElementById('submit'),err=document.getElementById('error');
  btn.disabled=true; err.textContent='';
  var serverHost = serverToggle.checked ? document.getElementById('serverHost').value.trim() : '';
  var serverPort = serverToggle.checked ? document.getElementById('serverPort').value.trim() : '';
  if(!serverHost) serverHost = location.hostname || '127.0.0.1';
  if(!serverPort) serverPort = defaultPort;
  fetch('/api/client-server-config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({host:serverHost,port:Number(serverPort)})})
    .then(function(r){return r.json().then(function(j){return {status:r.status,body:j};});})
    .then(function(c){
      if(c.status!==200||!c.body.ok){throw new Error(c.body.error||('服务器配置失败：HTTP '+c.status));}
      var customGuid = document.getElementById('guid').value.trim();
      var guid = guidToggle.checked ? (customGuid || configuredGuid) : configuredGuid;
      if(!guid){throw new Error('请展开“显示 GUID（可选）”并填写 GUID');}
      return fetch('/api/client-login',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({account:document.getElementById('account').value,password:document.getElementById('password').value,guid:guid})});
    })
    .then(function(r){return r.json().then(function(j){return {status:r.status,body:j};});})
    .then(function(x){if(x.status===200&&x.body.ok){location.replace('/');return;}err.textContent=x.body.error||('登录失败：HTTP '+x.status);btn.disabled=false;})
    .catch(function(e){err.textContent='错误：'+e.message;btn.disabled=false;});
});
</script></body></html>)html")
                .arg(QString::fromUtf8(configuredGuidJson_),
                     QString::number(defaultServerPort_))
                .toUtf8();
        respondLocalHtml(html);
    }

    void respondLocalHtml(const QByteArray& html) {
        localHandled_ = true;
        const QByteArray response =
            QByteArrayLiteral("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: ") +
            QByteArray::number(html.size()) +
            QByteArrayLiteral("\r\nConnection: close\r\n\r\n") + html;
        downstream_.write(response);
        downstream_.disconnectFromHost();
        QTimer::singleShot(1000, this, &QObject::deleteLater);
    }

    void respondLocal(int status, const QByteArray& json) {
        localHandled_ = true;
        const QByteArray reason = status == 200
                                      ? QByteArrayLiteral("OK")
                                      : QByteArrayLiteral("Bad Request");
        const QByteArray response =
            QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(status) + " " +
            reason + QByteArrayLiteral("\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: ") +
            QByteArray::number(json.size()) +
            QByteArrayLiteral("\r\nConnection: close\r\n\r\n") + json;
        downstream_.write(response);
        downstream_.disconnectFromHost();
        QTimer::singleShot(1000, this, &QObject::deleteLater);
    }

    void onUpstreamConnected() {
        if (pending_.isEmpty()) {
            return;
        }
        upstream_.write(pending_);
        pending_.clear();
    }

    void onUpstreamReady() {
        downstream_.write(upstream_.readAll());
    }

    void closeLater() {
        downstream_.disconnectFromHost();
        upstream_.disconnectFromHost();
        QTimer::singleShot(1000, this, &QObject::deleteLater);
    }

    ServerConfigController* config_ = nullptr;
    QTcpSocket downstream_{this};
    QTcpSocket upstream_{this};
    QByteArray pending_;
    QByteArray requestBuffer_;
    QByteArray configuredGuidJson_;
    bool headersDone_ = false;
    bool localConfig_ = false;
    bool localLogin_ = false;
    bool localHandled_ = false;
    int headerLength_ = 0;
    quint16 defaultServerPort_ = 19080;
    quint16 upstreamPort_ = 19080;
};

class HttpReverseProxy final : public QTcpServer {
public:
    HttpReverseProxy(const QString& host, quint16 port,
                     ServerConfigController* config, const QString& guid,
                     quint16 defaultServerPort, QObject* parent)
        : QTcpServer(parent), config_(config), upstreamHost_(host),
          upstreamPort_(port), clientGuid_(guid),
          defaultServerPort_(defaultServerPort) {}

    void setUpstream(const QString& host, quint16 port) {
        upstreamHost_ = host;
        upstreamPort_ = port;
    }

protected:
    void incomingConnection(qintptr descriptor) override {
        new HttpProxyLink(descriptor, upstreamHost_, upstreamPort_, config_,
                          clientGuid_, defaultServerPort_, this);
    }

private:
    ServerConfigController* config_ = nullptr;
    QString upstreamHost_;
    quint16 upstreamPort_;
    QString clientGuid_;
    quint16 defaultServerPort_ = 19080;
};

QString envOr(const char* name, const QString& fallback) {
    const QByteArray value = qgetenv(name);
    return value.isEmpty() ? fallback : QString::fromUtf8(value);
}

quint16 envPort(const char* name, quint16 fallback) {
    bool ok = false;
    const quint16 value = static_cast<quint16>(envOr(name, {}).toUShort(&ok));
    return ok && value != 0 ? value : fallback;
}

quint16 envPortAllowZero(const char* name, quint16 fallback) {
    const QString raw = envOr(name, {});
    if (raw.isEmpty()) {
        return fallback;
    }
    bool ok = false;
    const auto value = raw.toUShort(&ok);
    return ok ? static_cast<quint16>(value) : fallback;
}

bool isLocalUpstreamHost(const QString& value) {
    const QString host = value.trimmed();
    if (host.isEmpty()) {
        return false;
    }
    if (host.compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0 ||
        host == QLatin1String("127.0.0.1") || host == QLatin1String("::1")) {
        return true;
    }
    const QHostAddress address(host);
    if (address.isNull()) {
        return false;
    }
    if (address.isLoopback()) {
        return true;
    }
    const QList<QHostAddress> localAddresses = QNetworkInterface::allAddresses();
    for (const QHostAddress& local : localAddresses) {
        if (local == address) {
            return true;
        }
    }
    return false;
}

std::uint32_t envUInt(const char* name, std::uint32_t fallback) {
    bool ok = false;
    const auto value = envOr(name, {}).toULong(&ok);
    return ok ? static_cast<std::uint32_t>(value) : fallback;
}

std::string toStd(const QString& value) {
    return value.toStdString();
}

std::filesystem::path toPath(const QString& value) {
    return std::filesystem::path(value.toStdString());
}

QString digestHex(const filetransfer::FileTransferDigest& digest) {
    QString text;
    text.reserve(64);
    for (const auto byte : digest) {
        text += QString::number(byte, 16).rightJustified(2, QLatin1Char('0'));
    }
    return text;
}

QString optionValue(QCommandLineParser& parser,
                    const char* name,
                    const char* envName,
                    const QString& fallback) {
    if (parser.isSet(name)) {
        return parser.value(name);
    }
    return envOr(envName, fallback);
}

quint16 optionPort(QCommandLineParser& parser,
                   const char* name,
                   const char* envName,
                   quint16 fallback) {
    if (!parser.isSet(name)) {
        return envPort(envName, fallback);
    }
    bool ok = false;
    const auto value = parser.value(name).toUShort(&ok);
    return ok && value != 0 ? static_cast<quint16>(value) : fallback;
}

quint16 optionPortAllowZero(QCommandLineParser& parser,
                            const char* name,
                            const char* envName,
                            quint16 fallback) {
    if (!parser.isSet(name)) {
        return envPortAllowZero(envName, fallback);
    }
    bool ok = false;
    const auto value = parser.value(name).toUShort(&ok);
    return ok ? static_cast<quint16>(value) : fallback;
}

// Parses a value that the operator supplied explicitly.
//
// optionPort() replaces an invalid value with the default, which hides typos:
// an explicit "--tcp-port 0" silently started the node on the default port
// instead of being reported. Here an explicitly given value has to be valid,
// otherwise the caller reports it and the process exits.
bool optionPortStrict(QCommandLineParser& parser,
                       const char* name,
                       const char* envName,
                       quint16 fallback,
                       bool allowZero,
                       quint16* out,
                       QString* error) {
    QString raw;
    bool given = false;
    if (parser.isSet(name)) {
        raw = parser.value(name);
        given = true;
    } else {
        raw = envOr(envName, {});
        given = !raw.isEmpty();
    }
    if (!given || raw.isEmpty()) {
        *out = fallback;
        return true;
    }
    bool ok = false;
    const auto value = raw.toUShort(&ok);
    if (!ok) {
        *error = QStringLiteral("--%1 is not a valid port: %2")
                     .arg(QString::fromLatin1(name), raw);
        return false;
    }
    if (value == 0 && !allowZero) {
        *error = QStringLiteral("--%1 must not be zero")
                     .arg(QString::fromLatin1(name));
        return false;
    }
    *out = static_cast<quint16>(value);
    return true;
}

std::uint32_t optionUInt(QCommandLineParser& parser,
                         const char* name,
                         const char* envName,
                         std::uint32_t fallback) {
    if (!parser.isSet(name)) {
        return envUInt(envName, fallback);
    }
    bool ok = false;
    const auto value = parser.value(name).toULong(&ok);
    return ok ? static_cast<std::uint32_t>(value) : fallback;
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

bool applyGroupDatabaseOptions(QCommandLineParser& parser,
                               const QString& dbPath,
                               GroupServerOptions* options) {
    if (!options) {
        return false;
    }
    options->enabled = true;
    options->databasePath = toStd(dbPath);
    const QString driver = optionValue(parser, "db-driver", "SHAREPANEL_DB_DRIVER",
                                       QStringLiteral("sqlite"));
    options->databaseDriver = toStd(driver.trimmed().toLower());
    PostgresStoreOptions& pg = options->postgres;
    pg.host = toStd(optionValue(parser, "pg-host", "SHAREPANEL_PG_HOST",
                                QString::fromStdString(pg.host)));
    const QString portText = optionValue(parser, "pg-port", "SHAREPANEL_PG_PORT",
                                         QString::number(pg.port));
    bool portOk = false;
    const uint portValue = portText.toUInt(&portOk);
    if (!portOk || portValue == 0 || portValue > 65535) {
        qCritical().noquote()
            << "--pg-port is not a valid port:" << portText;
        return false;
    }
    pg.port = static_cast<std::uint16_t>(portValue);
    pg.databaseName = toStd(optionValue(parser, "pg-db", "SHAREPANEL_PG_DATABASE",
                                        QString::fromStdString(pg.databaseName)));
    pg.user = toStd(optionValue(parser, "pg-user", "SHAREPANEL_PG_USER",
                                QString::fromStdString(pg.user.empty() ? "postgres" : pg.user)));
    pg.password = toStd(envFirst({"SHAREPANEL_DB_PASSWORD",
                                  "SHAREPANEL_PG_PASSWORD",
                                  "PGPASSWORD"},
                                 QString::fromStdString(pg.password)));
    pg.sslMode = toStd(optionValue(parser, "pg-sslmode", "SHAREPANEL_PG_SSLMODE",
                                   QString::fromStdString(pg.sslMode)));
    pg.poolSize = optionUInt(parser, "pg-pool-size", "SHAREPANEL_PG_POOL_SIZE",
                             pg.poolSize);
    pg.connectTimeoutMs = optionUInt(parser, "pg-connect-timeout-ms",
                                     "SHAREPANEL_PG_CONNECT_TIMEOUT_MS",
                                     pg.connectTimeoutMs);
    return true;
}

QString dataDirectory() {
    QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (dir.isEmpty()) {
        dir = QDir::currentPath() + QStringLiteral("/sharepanel-data");
    }
    QDir().mkpath(dir);
    return dir;
}

void configureParser(QCommandLineParser* parser) {
    parser->setApplicationDescription(
        QStringLiteral("SharePanel cross-platform SDK host and standalone node"));
    parser->addHelpOption();
    parser->addVersionOption();

    parser->addOptions({
        QCommandLineOption(QStringList() << QStringLiteral("mode"),
                           QStringLiteral("server, client, broadcast-send or "
                                          "broadcast-receive"),
                           QStringLiteral("mode"), QStringLiteral("server")),
        QCommandLineOption(QStringList() << QStringLiteral("host"),
                           QStringLiteral("TCP server host"),
                           QStringLiteral("host"), QStringLiteral("127.0.0.1")),
        QCommandLineOption(QStringList() << QStringLiteral("tcp-port"),
                           QStringLiteral("TCP group port"),
                           QStringLiteral("port")),
        QCommandLineOption(QStringList() << QStringLiteral("udp-port"),
                           QStringLiteral("UDP group port; 0 disables it"),
                           QStringLiteral("port")),
        QCommandLineOption(QStringList() << QStringLiteral("ws-port"),
                           QStringLiteral("WebSocket group port; 0 disables it"),
                           QStringLiteral("port")),
        QCommandLineOption(QStringList() << QStringLiteral("db"),
                           QStringLiteral("SQLite group database path"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("super-admin"),
                           QStringLiteral("Super admin account"),
                           QStringLiteral("account")),
        QCommandLineOption(QStringList() << QStringLiteral("super-password"),
                           QStringLiteral("Super admin password"),
                           QStringLiteral("password")),
        QCommandLineOption(QStringList() << QStringLiteral("group-account"),
                           QStringLiteral("Bridge group account"),
                           QStringLiteral("account")),
        QCommandLineOption(QStringList() << QStringLiteral("group-password"),
                           QStringLiteral("Bridge group password"),
                           QStringLiteral("password")),
        QCommandLineOption(QStringList() << QStringLiteral("client-account"),
                           QStringLiteral("Client login account (ASCII; defaults to "
                                          "an ASCII name derived from --guid)"),
                           QStringLiteral("account")),
        QCommandLineOption(QStringList() << QStringLiteral("client-password"),
                           QStringLiteral("Client login password (defaults to "
                                          "--group-password)"),
                           QStringLiteral("password")),
        QCommandLineOption(QStringList() << QStringLiteral("group-name"),
                           QStringLiteral("Bridge group display name"),
                           QStringLiteral("name")),
        QCommandLineOption(QStringList() << QStringLiteral("group-id"),
                           QStringLiteral("Known bridge group id; otherwise "
                                          "read it from group authentication"),
                           QStringLiteral("id")),
        QCommandLineOption(QStringList() << QStringLiteral("guid"),
                           QStringLiteral("Local client GUID"),
                           QStringLiteral("guid")),
        QCommandLineOption(QStringList() << QStringLiteral("name"),
                           QStringLiteral("Local client display name"),
                           QStringLiteral("name")),
        QCommandLineOption(QStringList() << QStringLiteral("broker"),
                           QStringLiteral("MQTT broker URI; empty disables MQTT"),
                           QStringLiteral("uri")),
        QCommandLineOption(QStringList() << QStringLiteral("mqtt-topic"),
                           QStringLiteral("Base MQTT topic"),
                           QStringLiteral("topic")),
        QCommandLineOption(QStringList() << QStringLiteral("mqtt-subscribe-topic"),
                           QStringLiteral("MQTT subscribe topic; keep the base "
                                          "topic when group auth is enabled"),
                           QStringLiteral("topic")),
        QCommandLineOption(QStringList() << QStringLiteral("file"),
                           QStringLiteral("Local file to broadcast, push source or "
                                          "pull destination"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("file-op"),
                           QStringLiteral("Client file operation: push, pull, list, "
                                          "mkdir, delete, rmdir, checksum or sync"),
                           QStringLiteral("operation")),
        QCommandLineOption(QStringList() << QStringLiteral("target-guid"),
                           QStringLiteral("Target client GUID for file operations"),
                           QStringLiteral("guid")),
        QCommandLineOption(QStringList() << QStringLiteral("local-name"),
                           QStringLiteral("Pull destination name under --incoming-dir"),
                           QStringLiteral("name")),
        QCommandLineOption(QStringList() << QStringLiteral("root"),
                           QStringLiteral("File operation root: outgoing (default) "
                                          "or incoming"),
                           QStringLiteral("root"), QStringLiteral("outgoing")),
        QCommandLineOption(QStringList() << QStringLiteral("sync-action"),
                           QStringLiteral("Sync item action: copy (default), delete, "
                                          "rmdir or skip"),
                           QStringLiteral("action"), QStringLiteral("copy")),
        QCommandLineOption(QStringList() << QStringLiteral("remote-path"),
                           QStringLiteral("Receiver-relative broadcast path or "
                                          "file operation path"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("incoming-dir"),
                           QStringLiteral("Directory for received files"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("outgoing-dir"),
                           QStringLiteral("Directory for pull source files"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringList() << QStringLiteral("chunk-size"),
                           QStringLiteral("Broadcast chunk size in bytes"),
                           QStringLiteral("bytes")),
        QCommandLineOption(QStringList() << QStringLiteral("heartbeat-interval-ms"),
                           QStringLiteral("Interval of the heartbeat towards the "
                                          "group server in milliseconds"),
                           QStringLiteral("ms"), QStringLiteral("15000")),
        QCommandLineOption(QStringList() << QStringLiteral("heartbeat-timeout-multiplier"),
                           QStringLiteral("Number of missed heartbeats after "
                                          "which the group server counts as lost"),
                           QStringLiteral("count"), QStringLiteral("3")),
        QCommandLineOption(QStringList() << QStringLiteral("web-proxy-port"),
                           QStringLiteral("HTTP proxy listen port; 0 disables it"),
                           QStringLiteral("port"), QStringLiteral("19080")),
        QCommandLineOption(QStringList() << QStringLiteral("web-upstream-host"),
                           QStringLiteral("HTTP proxy upstream Web gateway host"),
                           QStringLiteral("host")),
        QCommandLineOption(QStringList() << QStringLiteral("web-upstream-port"),
                           QStringLiteral("HTTP proxy upstream Web gateway port"),
                           QStringLiteral("port"), QStringLiteral("19080")),
        QCommandLineOption(QStringList() << QStringLiteral("db-driver"),
                           QStringLiteral("Group database driver: sqlite or postgres"),
                           QStringLiteral("driver"), QStringLiteral("sqlite")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-host"),
                           QStringLiteral("PostgreSQL host"),
                           QStringLiteral("host")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-port"),
                           QStringLiteral("PostgreSQL port"),
                           QStringLiteral("port"), QStringLiteral("5432")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-db"),
                           QStringLiteral("PostgreSQL database name"),
                           QStringLiteral("name")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-user"),
                           QStringLiteral("PostgreSQL user"),
                           QStringLiteral("user")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-sslmode"),
                           QStringLiteral("PostgreSQL sslmode (disable, allow, prefer, require, verify-ca, verify-full)"),
                           QStringLiteral("mode")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-pool-size"),
                           QStringLiteral("PostgreSQL connection pool size"),
                           QStringLiteral("count")),
        QCommandLineOption(QStringList() << QStringLiteral("pg-connect-timeout-ms"),
                           QStringLiteral("PostgreSQL connection timeout in milliseconds"),
                           QStringLiteral("ms")),
    });
}

GroupClientProfile makeGroupClient(const QString& account,
                                   const QString& password,
                                   const QString& guid,
                                   const QString& name) {
    GroupClientProfile profile;
    profile.account = toStd(account);
    profile.password = toStd(password);
    profile.guid = toStd(guid);
    profile.name = toStd(name);
    profile.authHandler =
        [guid](bool ok, std::uint32_t groupId, const std::string& error) {
            qInfo().noquote() << "group auth guid=" << guid << "ok=" << ok
                              << "groupId=" << groupId
                              << "error=" << QString::fromStdString(error);
        };
    profile.peerListHandler =
        [](const std::vector<GroupPeerInfo>& peers, const std::string&) {
            qInfo().noquote() << "group peers=" << peers.size();
        };
    return profile;
}

bool ensureBridgeGroup(GroupAdminHandle* admin,
                       const QString& account,
                       const QString& password,
                       const QString& name,
                       const QString& superAdmin,
                       const QString& superPassword,
                       GroupInfo* out,
                       QString* error) {
    std::vector<GroupInfo> groups;
    auto result = admin->listGroups(&groups);
    if (!result.ok()) {
        *error = QString::fromStdString(result.message);
        return false;
    }
    for (const GroupInfo& group : groups) {
        if (QString::fromStdString(group.account) == account) {
            *out = group;
            return true;
        }
    }

    GroupInfo created;
    result = admin->createGroup(toStd(superAdmin), toStd(superPassword),
                                toStd(account), toStd(password), toStd(name),
                                0, &created);
    if (!result.ok()) {
        *error = QString::fromStdString(result.message);
        return false;
    }
    *out = created;
    return true;
}

// Group clients log in with individual client accounts; the group is resolved
// from the client guid, never from the login account. Derive a stable ASCII
// account from the guid by default (accounts must not contain Chinese chars).
QString defaultClientAccount(const QString& guid) {
    QString sanitized;
    for (const QChar ch : guid) {
        const ushort code = ch.unicode();
        if ((code >= 'a' && code <= 'z') || (code >= 'A' && code <= 'Z') ||
            (code >= '0' && code <= '9') || ch == QLatin1Char('-') ||
            ch == QLatin1Char('_')) {
            sanitized.append(ch);
        } else {
            sanitized.append(QLatin1Char('x'));
        }
    }
    return sanitized.isEmpty() ? QStringLiteral("node-client")
                               : QStringLiteral("node-client-") + sanitized;
}

// Find the bridge group by its (unchanged) group account and make sure a
// client account exists for this guid before the connection authenticates.
// A zero groupId means "resolve it from groupAccount" via listGroups.
bool ensureClientAccount(GroupAdminHandle* admin,
                         const QString& superAccount,
                         const QString& superPassword,
                         const QString& groupAccount,
                         const QString& groupPassword,
                         const QString& account,
                         const QString& guid,
                         std::uint32_t groupId,
                         const QString& password,
                         const QString& displayName,
                         QString* error) {
    if (groupId == 0 && !groupAccount.isEmpty()) {
        std::vector<GroupInfo> groups;
        auto result = admin->listGroups(&groups);
        if (!result.ok()) {
            *error = QString::fromStdString(result.message);
            return false;
        }
        bool found = false;
        for (const GroupInfo& group : groups) {
            if (QString::fromStdString(group.account) == groupAccount) {
                groupId = group.groupId;
                found = true;
                break;
            }
        }
        if (!found) {
            *error = QStringLiteral("bridge group not found: %1").arg(groupAccount);
            return false;
        }
    }
    if (groupId == 0) {
        *error = QStringLiteral("unknown bridge group id");
        return false;
    }

    // A locally empty database (e.g. a freshly installed mobile client that
    // was given a known group id) has no group record yet. Bootstrap it with
    // the bridge credentials so client-account provisioning can proceed.
    {
        std::vector<GroupInfo> groups;
        auto listed = admin->listGroups(&groups);
        if (!listed.ok()) {
            *error = QString::fromStdString(listed.message);
            return false;
        }
        bool groupExists = false;
        for (const GroupInfo& group : groups) {
            if (group.groupId == groupId) {
                groupExists = true;
                break;
            }
        }
        if (!groupExists) {
            auto created = admin->createGroup(
                toStd(superAccount), toStd(superPassword),
                toStd(groupAccount), toStd(groupPassword),
                toStd(displayName.isEmpty() ? groupAccount : displayName),
                groupId, nullptr);
            if (!created.ok()) {
                *error = QString::fromStdString(created.message);
                return false;
            }
        }
    }

    std::vector<ClientAccountInfo> accounts;
    auto result = admin->listClientAccounts(toStd(superAccount), toStd(superPassword),
                                            groupId, &accounts);
    if (!result.ok()) {
        *error = QString::fromStdString(result.message);
        return false;
    }
    for (const ClientAccountInfo& info : accounts) {
        if (QString::fromStdString(info.account) == account) {
            if (QString::fromStdString(info.guid) != guid) {
                *error = QStringLiteral("client account %1 belongs to guid %2, not %3")
                             .arg(account, QString::fromStdString(info.guid), guid);
                return false;
            }
            return true;
        }
    }
    result = admin->createClientAccount(toStd(superAccount), toStd(superPassword),
                                        toStd(account), toStd(guid), groupId,
                                        toStd(password), toStd(displayName),
                                        nullptr);
    if (!result.ok()) {
        *error = QString::fromStdString(result.message);
        return false;
    }
    return true;
}

// Open the same group database the bridge server uses, provision the client
// account and return the credentials the connection should log in with.
bool prepareClientLogin(QCommandLineParser& parser,
                        const QString& groupAccount,
                        std::uint32_t knownGroupId,
                        const QString& guid,
                        const QString& name,
                        const QString& groupPassword,
                        QString* clientAccount,
                        QString* clientPassword,
                        QString* error) {
    *clientAccount = optionValue(parser, "client-account", "SHAREPANEL_CLIENT_ACCOUNT",
                                 defaultClientAccount(guid));
    *clientPassword = optionValue(parser, "client-password", "SHAREPANEL_CLIENT_PASSWORD",
                                  groupPassword);
    const QString superAdmin = optionValue(
        parser, "super-admin", "SHAREPANEL_SUPER_ADMIN",
        QString::fromLatin1(kSuperAdminAccount));
    const QString superPassword = optionValue(
        parser, "super-password", "SHAREPANEL_SUPER_PASSWORD",
        QString::fromLatin1(kSuperAdminInitialPassword));
    const QString dbPath = optionValue(
        parser, "db", "SHAREPANEL_DB",
        dataDirectory() + QStringLiteral("/sharepanel_groups.sqlite3"));

    GroupServerOptions adminOptions;
    if (!applyGroupDatabaseOptions(parser, dbPath, &adminOptions)) {
        return 2;
    }
    GroupAdminHandle admin;
    auto result = SharePanelSdk::openGroupDatabase(adminOptions, &admin);
    if (!result.ok()) {
        *error = QString::fromStdString(result.message);
        return false;
    }
    const bool ok = ensureClientAccount(&admin, superAdmin, superPassword,
                                        groupAccount, groupPassword,
                                        *clientAccount, guid,
                                        knownGroupId, *clientPassword, name, error);
    admin.close();
    return ok;
}

MqttOptions makeMqttOptions(const QString& broker,
                            const QString& topic,
                            const QString& subscribeTopic,
                            const GroupClientProfile& profile,
                            const GroupServerOptions& groupServer = {}) {
    MqttOptions options;
    options.brokerUri = toStd(broker);
    options.topic = toStd(topic);
    options.subscribeTopic =
        subscribeTopic.isEmpty() ? toStd(topic) : toStd(subscribeTopic);
    options.groupClient = profile;
    options.groupServer = groupServer;
    return options;
}

int runClientFileOp(QCoreApplication& app, QCommandLineParser& parser) {
    const QString operation = optionValue(parser, "file-op", "SHAREPANEL_FILE_OP", {})
                                  .trimmed().toLower();
    static const QStringList supported{
        QStringLiteral("push"),    QStringLiteral("pull"),
        QStringLiteral("list"),    QStringLiteral("mkdir"),
        QStringLiteral("delete"),  QStringLiteral("rmdir"),
        QStringLiteral("checksum"), QStringLiteral("sync")};
    if (!supported.contains(operation)) {
        qCritical().noquote() << "--file-op must be one of" << supported.join(QStringLiteral(", "));
        return 2;
    }
    const QString targetGuid = optionValue(parser, "target-guid",
                                           "SHAREPANEL_TARGET_GUID", {}).trimmed();
    if (targetGuid.isEmpty()) {
        qCritical() << "--file-op requires --target-guid";
        return 2;
    }
    const QString rootName = optionValue(parser, "root", "SHAREPANEL_FILE_ROOT",
                                         QStringLiteral("outgoing"))
                                 .trimmed().toLower();
    if (rootName != QStringLiteral("incoming") &&
        rootName != QStringLiteral("outgoing")) {
        qCritical() << "--root must be incoming or outgoing";
        return 2;
    }
    const bool incomingRoot = rootName == QStringLiteral("incoming");
    const QString remoteText = optionValue(parser, "remote-path",
                                           "SHAREPANEL_REMOTE_PATH", {});
    const QString localFile = optionValue(parser, "file", "SHAREPANEL_FILE", {});
    const QString localName = optionValue(parser, "local-name",
                                          "SHAREPANEL_LOCAL_NAME", {});
    const QString defaultDir = dataDirectory();
    const QString incoming = optionValue(parser, "incoming-dir",
                                         "SHAREPANEL_INCOMING",
                                         defaultDir + QStringLiteral("/incoming"));
    const QString outgoing = optionValue(parser, "outgoing-dir",
                                         "SHAREPANEL_OUTGOING",
                                         defaultDir + QStringLiteral("/outgoing"));
    QDir().mkpath(incoming);
    QDir().mkpath(outgoing);

    std::filesystem::path pushSource;
    std::filesystem::path pullDestination;
    std::string remotePath = toStd(remoteText);
    filetransfer::FileSystemAction fsAction = filetransfer::FileSystemAction::Mkdir;
    filetransfer::SyncAction syncAction = filetransfer::SyncAction::Copy;
    std::string syncSource;

    if (operation == QStringLiteral("push")) {
        if (localFile.isEmpty()) {
            qCritical() << "push requires --file";
            return 2;
        }
        pushSource = toPath(localFile);
        if (QFileInfo(localFile).isRelative() && !std::filesystem::exists(pushSource)) {
            pushSource = toPath(QDir(outgoing).filePath(localFile));
        }
        std::error_code error;
        if (!std::filesystem::is_regular_file(pushSource, error)) {
            qCritical().noquote() << "push source not found:"
                                  << QString::fromStdString(pushSource.string());
            return 2;
        }
        if (remotePath.empty()) {
            remotePath = QFileInfo(localFile).fileName().toStdString();
        }
    } else if (operation == QStringLiteral("pull")) {
        if (remotePath.empty()) {
            qCritical() << "pull requires --remote-path";
            return 2;
        }
        const QString destination = !localFile.isEmpty()
                                        ? localFile
                                        : (!localName.isEmpty()
                                               ? QDir(incoming).filePath(localName)
                                               : QDir(incoming).filePath(
                                                     remoteText.section(QLatin1Char('/'), -1)));
        pullDestination = toPath(QFileInfo(destination).isRelative()
                                     ? QDir(incoming).filePath(destination)
                                     : destination);
        QDir().mkpath(QFileInfo(QString::fromStdString(
                          pullDestination.parent_path().string())).absolutePath());
    } else if (operation == QStringLiteral("mkdir") ||
               operation == QStringLiteral("delete") ||
               operation == QStringLiteral("rmdir")) {
        if (remotePath.empty()) {
            qCritical().noquote() << operation << "requires --remote-path";
            return 2;
        }
        fsAction = operation == QStringLiteral("mkdir")
                       ? filetransfer::FileSystemAction::Mkdir
                       : (operation == QStringLiteral("delete")
                              ? filetransfer::FileSystemAction::Delete
                              : filetransfer::FileSystemAction::Rmdir);
    } else if (operation == QStringLiteral("checksum")) {
        if (remotePath.empty()) {
            qCritical() << "checksum requires --remote-path";
            return 2;
        }
    } else if (operation == QStringLiteral("sync")) {
        if (remotePath.empty()) {
            qCritical() << "sync requires --remote-path as the target path";
            return 2;
        }
        const QString action = optionValue(parser, "sync-action",
                                           "SHAREPANEL_SYNC_ACTION",
                                           QStringLiteral("copy"))
                                   .trimmed().toLower();
        if (action == QStringLiteral("delete")) {
            syncAction = filetransfer::SyncAction::Delete;
        } else if (action == QStringLiteral("rmdir")) {
            syncAction = filetransfer::SyncAction::Rmdir;
        } else if (action == QStringLiteral("skip")) {
            syncAction = filetransfer::SyncAction::Skip;
        } else if (action != QStringLiteral("copy")) {
            qCritical() << "--sync-action must be copy, delete, rmdir or skip";
            return 2;
        }
        if (syncAction == filetransfer::SyncAction::Copy) {
            if (localFile.isEmpty()) {
                qCritical() << "sync copy requires --file as the source path";
                return 2;
            }
            syncSource = toStd(localFile);
        }
    }

    const QString host = optionValue(parser, "host", "SHAREPANEL_HOST",
                                     QStringLiteral("127.0.0.1"));
    quint16 tcpPort = 0;
    QString tcpPortError;
    if (!optionPortStrict(parser, "tcp-port", "SHAREPANEL_TCP_PORT", 19020,
                          /*allowZero=*/false, &tcpPort, &tcpPortError)) {
        qCritical().noquote() << tcpPortError;
        return 2;
    }
    const QString account = optionValue(parser, "group-account",
                                        "SHAREPANEL_GROUP",
                                        QStringLiteral("admin1"));
    const QString password = optionValue(parser, "group-password",
                                         "SHAREPANEL_GROUP_PASSWORD",
                                         QStringLiteral("secret"));
    const QString guid = optionValue(parser, "guid", "SHAREPANEL_GUID",
                                     QStringLiteral("guid-node-client"));
    const QString name = optionValue(parser, "name", "SHAREPANEL_NAME",
                                     QStringLiteral("SharePanel Node"));

    QString clientAccount;
    QString clientPassword;
    QString loginError;
    const std::uint32_t clientGroupId = optionUInt(parser, "group-id",
                                                   "SHAREPANEL_GROUP_ID", 0);
    if (!prepareClientLogin(parser, account, clientGroupId, guid, name, password,
                            &clientAccount, &clientPassword, &loginError)) {
        qCritical().noquote() << "prepare client account failed:" << loginError;
        return 2;
    }

    TcpClientHandle client;
    filetransfer::FileTransferOptions fileOptions;
    fileOptions.selfGuid = toStd(guid);
    fileOptions.incomingDirectory = toPath(incoming);
    fileOptions.outgoingRoot = toPath(outgoing);
    fileOptions.chunkSize = optionUInt(parser, "chunk-size",
                                       "SHAREPANEL_CHUNK_SIZE",
                                       static_cast<std::uint32_t>(
                                           filetransfer::kDefaultChunkBytes));
    auto fileService = std::make_shared<filetransfer::FileTransferService>(
        fileOptions, [&client](const std::string&, const Bytes& wire) {
            return client.send(wire);
        });

    bool finished = false;
    bool succeeded = false;
    QString resultText;
    std::string activeId;
    const auto complete = [&](bool ok, const QString& message) {
        if (finished) {
            return;
        }
        finished = true;
        succeeded = ok;
        resultText = message;
        (ok ? qInfo() : qCritical()).noquote() << message;
        app.quit();
    };
    fileService->setEventHandler(
        [&](const filetransfer::FileTransferEvent& event) {
            qInfo().noquote() << "file event type=" << static_cast<int>(event.type)
                              << "id=" << QString::fromStdString(event.transferId)
                              << "peer=" << QString::fromStdString(event.peerGuid)
                              << "bytes=" << event.transferredBytes << "/"
                              << event.totalSize
                              << "error=" << QString::fromStdString(
                                     filetransfer::errorCodeName(event.error))
                              << "message=" << QString::fromStdString(event.message);
            if (!activeId.empty() && event.transferId != activeId) {
                return;
            }
            if (event.type == filetransfer::EventType::Completed) {
                complete(true, QStringLiteral("file %1 completed id=%2 path=%3 bytes=%4/%5")
                                   .arg(operation,
                                        QString::fromStdString(event.transferId),
                                        QString::fromStdString(event.path))
                                   .arg(event.transferredBytes)
                                   .arg(event.totalSize));
            } else if (event.type == filetransfer::EventType::Failed ||
                       event.type == filetransfer::EventType::Cancelled) {
                complete(false, QStringLiteral("file %1 failed id=%2 error=%3 message=%4")
                                    .arg(operation,
                                         QString::fromStdString(event.transferId),
                                         QString::fromStdString(
                                             filetransfer::errorCodeName(event.error)),
                                         QString::fromStdString(event.message)));
            }
        });

    TcpClientOptions clientOptions;
    clientOptions.host = toStd(host);
    clientOptions.port = tcpPort;
    // The heartbeat confirms that the group server is still serving. It is
    // answered inside the event loop of the group server, so a group server
    // that is stuck stops answering and the client notices it.
    clientOptions.heartbeat.enabled = true;
    clientOptions.heartbeat.intervalMs = optionUInt(
        parser, "heartbeat-interval-ms", "SHAREPANEL_HEARTBEAT_INTERVAL_MS",
        15000);
    clientOptions.heartbeat.timeoutMultiplier = optionUInt(
        parser, "heartbeat-timeout-multiplier",
        "SHAREPANEL_HEARTBEAT_TIMEOUT_MULTIPLIER", 3);
    clientOptions.heartbeatHandler =
        [](sdk::HeartbeatStatus status, const Bytes&, std::uint64_t,
           std::uint32_t) {
            if (status == sdk::HeartbeatStatus::Timeout) {
                qWarning().noquote()
                    << "group server did not answer the heartbeat";
            }
        };
    clientOptions.groupClient =
        makeGroupClient(clientAccount, clientPassword, guid, name);
    clientOptions.groupClient.dataMessageHandler =
        [fileService](const std::string& sender, const Bytes& wire) {
            std::string error;
            if (!fileService->handleFrame(sender, wire, &error) || !error.empty()) {
                qWarning().noquote() << "drop file frame from"
                                     << QString::fromStdString(sender)
                                     << "error=" << QString::fromStdString(error);
            }
        };
    auto result = SharePanelSdk::connectTcpClient(clientOptions, &client);
    if (!result.ok()) {
        qCritical().noquote() << "connect TCP failed:"
                              << QString::fromStdString(result.message);
        return 2;
    }
    qInfo().noquote() << "tcp client connected host=" << host << "port=" << tcpPort;

    const auto runOperation = [&]() {
        std::string id;
        sdk::Result started;
        if (operation == QStringLiteral("push")) {
            started = fileService->pushFile(toStd(targetGuid), pushSource, remotePath, &id);
        } else if (operation == QStringLiteral("pull")) {
            started = fileService->pullFile(toStd(targetGuid), remotePath,
                                            pullDestination, &id);
        } else if (operation == QStringLiteral("list")) {
            started = fileService->listDirectory(
                toStd(targetGuid), remotePath, incomingRoot,
                [&](const sdk::Result& result,
                    const std::vector<filetransfer::FileListEntry>& entries,
                    const std::string&) {
                    if (!result.ok()) {
                        complete(false, QStringLiteral("list failed: %1")
                                            .arg(QString::fromStdString(result.message)));
                        return;
                    }
                    QStringList lines;
                    for (const auto& entry : entries) {
                        lines << QStringLiteral("%1 %2 %3 %4")
                                     .arg(entry.directory ? QStringLiteral("dir")
                                                          : QStringLiteral("file"))
                                     .arg(QString::fromStdString(entry.path))
                                     .arg(entry.size)
                                     .arg(entry.hasSha256 ? digestHex(entry.sha256)
                                                          : QStringLiteral("-"));
                    }
                    complete(true, QStringLiteral("list completed path=%1 entries=%2\n%3")
                                       .arg(remoteText)
                                       .arg(entries.size())
                                       .arg(lines.join(QStringLiteral("\n"))));
                },
                &id);
        } else if (operation == QStringLiteral("checksum")) {
            started = fileService->requestChecksum(
                toStd(targetGuid), remotePath, incomingRoot,
                [&](const sdk::Result& result,
                    const filetransfer::FileTransferDigest& digest,
                    bool hasSha256, const std::string&) {
                    if (!result.ok() || !hasSha256) {
                        complete(false, QStringLiteral("checksum failed: %1")
                                            .arg(result.ok()
                                                     ? QStringLiteral("peer returned no digest")
                                                     : QString::fromStdString(result.message)));
                        return;
                    }
                    complete(true, QStringLiteral("checksum path=%1 sha256=%2")
                                       .arg(remoteText, digestHex(digest)));
                },
                &id);
        } else {
            const auto ackHandler = [&](const sdk::Result& result, const std::string&) {
                if (!result.ok()) {
                    complete(false, QStringLiteral("%1 failed: %2")
                                        .arg(operation,
                                             QString::fromStdString(result.message)));
                    return;
                }
                complete(true, QStringLiteral("%1 completed path=%2")
                                   .arg(operation, remoteText));
            };
            if (operation == QStringLiteral("sync")) {
                filetransfer::FileSyncItem item;
                item.sourcePath = syncSource;
                item.targetPath = remotePath;
                item.action = syncAction;
                started = fileService->syncFiles(toStd(targetGuid), {item},
                                                 ackHandler, &id);
            } else {
                started = fileService->requestFileSystemAction(
                    toStd(targetGuid), remotePath, incomingRoot, fsAction,
                    ackHandler, &id);
            }
        }
        if (!started.ok()) {
            complete(false, QStringLiteral("file %1 start failed: %2")
                                .arg(operation,
                                     QString::fromStdString(started.message)));
            return;
        }
        activeId = id;
        qInfo().noquote() << "file op" << operation
                          << "started=" << QString::fromStdString(
                                 sdk::statusName(started.status))
                          << "id=" << QString::fromStdString(id);
    };

    auto* startTimer = new QTimer(&app);
    QObject::connect(startTimer, &QTimer::timeout, &app, [&]() {
        if (!client.groupAuthState().authenticated) {
            return;
        }
        startTimer->stop();
        runOperation();
    });
    startTimer->start(20);
    QTimer::singleShot(30000, &app, [&]() {
        if (!finished) {
            complete(false, QStringLiteral("file %1 timed out").arg(operation));
        }
    });

    app.exec();
    if (!finished) {
        if (resultText.isEmpty()) {
            qCritical() << "file operation stopped without result";
        } else {
            qCritical().noquote() << resultText;
        }
        return 3;
    }
    return succeeded ? 0 : 3;
}

int runServer(QCoreApplication& app, QCommandLineParser& parser) {
    const QString defaultDir = dataDirectory();
    const QString dbPath = optionValue(parser, "db", "SHAREPANEL_DB",
                                       defaultDir + QStringLiteral("/sharepanel_groups.sqlite3"));
    const QString superAdmin = optionValue(parser, "super-admin",
                                           "SHAREPANEL_SUPER_ADMIN",
                                           QStringLiteral("admin"));
    const QString superPassword = optionValue(parser, "super-password",
                                              "SHAREPANEL_SUPER_PASSWORD",
                                              QStringLiteral("admin"));
    const QString groupAccount = optionValue(parser, "group-account",
                                             "SHAREPANEL_GROUP",
                                             QStringLiteral("admin1"));
    const QString groupPassword = optionValue(parser, "group-password",
                                              "SHAREPANEL_GROUP_PASSWORD",
                                              QStringLiteral("secret"));
    const QString groupName = optionValue(parser, "group-name",
                                          "SHAREPANEL_GROUP_NAME",
                                          QStringLiteral("SharePanel Bridge"));
    quint16 tcpPort = 0;
    QString tcpPortError;
    if (!optionPortStrict(parser, "tcp-port", "SHAREPANEL_TCP_PORT", 19020,
                          /*allowZero=*/false, &tcpPort, &tcpPortError)) {
        qCritical().noquote() << tcpPortError;
        return 2;
    }
    quint16 udpPort = 0;
    quint16 wsPort = 0;
    QString portError;
    if (!optionPortStrict(parser, "udp-port", "SHAREPANEL_UDP_PORT", 0,
                          /*allowZero=*/true, &udpPort, &portError) ||
        !optionPortStrict(parser, "ws-port", "SHAREPANEL_WS_PORT", 0,
                          /*allowZero=*/true, &wsPort, &portError)) {
        qCritical().noquote() << portError;
        return 2;
    }
    const QString broker = optionValue(parser, "broker",
                                       "SHAREPANEL_MQTT_BROKER", {});
    const QString mqttTopic = optionValue(parser, "mqtt-topic",
                                          "SHAREPANEL_MQTT_TOPIC",
                                          QStringLiteral("sharepanel/mqtt"));
    const QString mqttSubscribe = optionValue(parser, "mqtt-subscribe-topic",
                                              "SHAREPANEL_MQTT_SUBSCRIBE_TOPIC",
                                              mqttTopic);

    GroupServerOptions groupOptions;
    if (!applyGroupDatabaseOptions(parser, dbPath, &groupOptions)) {
        return 2;
    }

    GroupAdminHandle admin;
    auto result = SharePanelSdk::openGroupDatabase(groupOptions, &admin);
    if (!result.ok()) {
        qCritical().noquote() << "open group database failed:"
                              << QString::fromStdString(result.message);
        return 2;
    }
    GroupInfo group;
    QString groupError;
    if (!ensureBridgeGroup(&admin, groupAccount, groupPassword, groupName,
                           superAdmin, superPassword, &group, &groupError)) {
        qCritical().noquote() << "ensure bridge group failed:" << groupError;
        return 3;
    }
    qInfo().noquote() << "bridge group account=" << groupAccount
                      << "id=" << group.groupId;

    TcpServerHandle tcp;
    TcpServerOptions tcpOptions;
    tcpOptions.port = tcpPort;
    tcpOptions.groupServer = groupOptions;
    result = SharePanelSdk::startTcpServer(tcpOptions, &tcp);
    if (!result.ok()) {
        qCritical().noquote() << "start TCP server failed:"
                              << QString::fromStdString(result.message);
        return 4;
    }
    qInfo().noquote() << "tcp server listening on port" << tcpPort;

    ServerHandle udp;
    if (udpPort != 0) {
        UdpServerOptions udpOptions;
        udpOptions.port = udpPort;
        udpOptions.groupServer = groupOptions;
        result = SharePanelSdk::startUdpServer(udpOptions, &udp);
        if (!result.ok()) {
            qCritical().noquote() << "start UDP server failed:"
                                  << QString::fromStdString(result.message);
            return 5;
        }
        qInfo().noquote() << "udp server listening on port" << udpPort;
    }

    WebSocketHandle ws;
    if (wsPort != 0) {
        WebSocketServerOptions wsOptions;
        wsOptions.url = QStringLiteral("ws://0.0.0.0:%1").arg(wsPort).toStdString();
        wsOptions.topic = toStd(mqttTopic);
        wsOptions.groupServer = groupOptions;
        result = SharePanelSdk::startWebSocketServer(wsOptions, &ws);
        if (!result.ok()) {
            qCritical().noquote() << "start WebSocket server failed:"
                                  << QString::fromStdString(result.message);
            return 6;
        }
        qInfo().noquote() << "websocket server listening on port" << wsPort;
    }

    MqttHandle mqtt;
    if (!broker.isEmpty()) {
        MqttServerOptions mqttOptions =
            makeMqttOptions(broker, mqttTopic, mqttSubscribe, {}, groupOptions);
        result = SharePanelSdk::startMqttServer(mqttOptions, &mqtt);
        if (!result.ok()) {
            qCritical().noquote() << "start MQTT bridge failed:"
                                  << QString::fromStdString(result.message);
            return 7;
        }
        qInfo().noquote() << "mqtt bridge connected topic=" << mqttTopic;
    }

    installStopWatcher(app);
    return app.exec();
}

int runClient(QCoreApplication& app, QCommandLineParser& parser) {
    if (parser.isSet("file-op") || !envOr("SHAREPANEL_FILE_OP", {}).isEmpty()) {
        return runClientFileOp(app, parser);
    }

    QString host = optionValue(parser, "host", "SHAREPANEL_HOST",
                                QStringLiteral("127.0.0.1"));
    quint16 tcpPort = 0;
    QString tcpPortError;
    if (!optionPortStrict(parser, "tcp-port", "SHAREPANEL_TCP_PORT", 19020,
                          /*allowZero=*/false, &tcpPort, &tcpPortError)) {
        qCritical().noquote() << tcpPortError;
        return 2;
    }
    const QString defaultDir = dataDirectory();
    const QString account = optionValue(parser, "group-account",
                                        "SHAREPANEL_GROUP",
                                        QStringLiteral("admin1"));
    const QString password = optionValue(parser, "group-password",
                                         "SHAREPANEL_GROUP_PASSWORD",
                                         QStringLiteral("secret"));
    const QString guid = optionValue(parser, "guid", "SHAREPANEL_GUID",
                                     QStringLiteral("guid-node-client"));
    const QString name = optionValue(parser, "name", "SHAREPANEL_NAME",
                                     QStringLiteral("SharePanel Node"));

    ServerConfigController configController(clientConfigPath(), &app);
    quint16 savedServerPort = 0;
    if (configController.hasConfig()) {
        host = configController.host();
        savedServerPort = configController.port();
        qInfo().noquote() << "server config loaded host=" << host
                          << "port=" << savedServerPort;
    }

    QString clientAccount;
    QString clientPassword;
    QString loginError;
    const std::uint32_t clientGroupId = optionUInt(parser, "group-id",
                                                   "SHAREPANEL_GROUP_ID", 0);
    if (!prepareClientLogin(parser, account, clientGroupId, guid, name, password,
                            &clientAccount, &clientPassword, &loginError)) {
        qCritical().noquote() << "prepare client account failed:" << loginError;
        return 2;
    }

    const QString incoming = optionValue(parser, "incoming-dir",
                                         "SHAREPANEL_INCOMING",
                                         defaultDir + QStringLiteral("/incoming"));
    const QString outgoing = optionValue(parser, "outgoing-dir",
                                         "SHAREPANEL_OUTGOING",
                                         defaultDir + QStringLiteral("/outgoing"));
    QDir().mkpath(incoming);
    QDir().mkpath(outgoing);

    struct ClientRuntime {
        TcpClientHandle client;
        TcpClientOptions options;
    };
    auto runtime = std::make_shared<ClientRuntime>();
    HttpReverseProxy* proxyPtr = nullptr;
    QTimer* authTimerPtr = nullptr;

    filetransfer::FileTransferOptions fileOptions;
    fileOptions.selfGuid = toStd(guid);
    fileOptions.incomingDirectory = toPath(incoming);
    fileOptions.outgoingRoot = toPath(outgoing);
    fileOptions.chunkSize = optionUInt(parser, "chunk-size",
                                       "SHAREPANEL_CHUNK_SIZE",
                                       static_cast<std::uint32_t>(
                                           filetransfer::kDefaultChunkBytes));
    auto fileService = std::make_shared<filetransfer::FileTransferService>(
        fileOptions, [runtime](const std::string&, const Bytes& wire) {
            return runtime->client.send(wire);
        });
    fileService->setEventHandler([](const filetransfer::FileTransferEvent& event) {
        qInfo().noquote() << "file event type=" << static_cast<int>(event.type)
                          << "id=" << QString::fromStdString(event.transferId)
                          << "peer=" << QString::fromStdString(event.peerGuid)
                          << "bytes=" << event.transferredBytes << "/"
                          << event.totalSize
                          << "error=" << QString::fromStdString(
                                 filetransfer::errorCodeName(event.error));
    });

    runtime->options.host = toStd(host);
    runtime->options.port = tcpPort;
    runtime->options.groupClient =
        makeGroupClient(clientAccount, clientPassword, guid, name);
    runtime->options.groupClient.dataMessageHandler =
        [fileService](const std::string& senderGuid, const Bytes& payload) {
            std::string error;
            if (!fileService->handleFrame(senderGuid, payload, &error) ||
                !error.empty()) {
                qWarning().noquote() << "drop file frame from"
                                     << QString::fromStdString(senderGuid)
                                     << "bytes=" << payload.size()
                                     << "error=" << QString::fromStdString(error);
            }
        };

    auto reconnectTcp = [&](const QString& newHost, quint16 newPort) {
        runtime->client.close();
        runtime->options.host = toStd(newHost);
        runtime->options.port = newPort;
        TcpClientHandle next;
        const auto result = SharePanelSdk::connectTcpClient(runtime->options, &next);
        if (!result.ok()) {
            qCritical().noquote() << "reconnect TCP failed:"
                                  << QString::fromStdString(result.message);
            return;
        }
        runtime->client = std::move(next);
        qInfo().noquote() << "tcp client reconnected host=" << newHost
                          << "port=" << newPort;
        if (authTimerPtr) {
            authTimerPtr->start(20);
        }
    };

    const quint16 webProxyPort = optionPortAllowZero(
        parser, "web-proxy-port", "SHAREPANEL_WEB_PROXY_PORT", 19080);
    if (webProxyPort == 0) {
        qInfo().noquote() << "web proxy disabled by configuration";
    } else {
        const QString upstreamHost =
            savedServerPort != 0
                ? host
                : optionValue(parser, "web-upstream-host",
                              "SHAREPANEL_WEB_UPSTREAM_HOST", host);
        quint16 upstreamPort = savedServerPort;
        if (upstreamPort == 0) {
            QString upstreamError;
            if (!optionPortStrict(parser, "web-upstream-port",
                                  "SHAREPANEL_WEB_UPSTREAM_PORT", 19080,
                                  /*allowZero=*/false, &upstreamPort,
                                  &upstreamError)) {
                qCritical().noquote() << upstreamError;
                return 2;
            }
        }
        if (webProxyPort == upstreamPort && isLocalUpstreamHost(upstreamHost)) {
            qInfo().noquote() << "web proxy skipped to avoid local port conflict"
                              << "port=" << webProxyPort
                              << "upstream=" << upstreamHost << ":" << upstreamPort;
        } else {
            proxyPtr = new HttpReverseProxy(upstreamHost, upstreamPort,
                                            &configController, guid,
                                            upstreamPort, &app);
            if (!proxyPtr->listen(QHostAddress::Any, webProxyPort)) {
                qCritical().noquote() << "web proxy listen failed port=" << webProxyPort
                                      << "error=" << proxyPtr->errorString();
                return 3;
            }
            qInfo().noquote() << "web proxy listening port=" << webProxyPort
                              << "upstream=" << upstreamHost << ":" << upstreamPort;
        }
    }

    auto result = SharePanelSdk::connectTcpClient(runtime->options, &runtime->client);
    if (!result.ok()) {
        qWarning().noquote()
            << "connect TCP failed; waiting for web configuration:"
            << QString::fromStdString(result.message);
    } else {
        qInfo().noquote() << "tcp client connected host=" << host
                          << "port=" << tcpPort;
    }

    configController.setChangedCallback(
        [&](const QString& newHost, quint16 /*newPort*/) {
            if (proxyPtr) {
                proxyPtr->setUpstream(newHost, configController.port());
            }
            reconnectTcp(newHost, tcpPort);
        });

    auto* authTimer = new QTimer(&app);
    authTimerPtr = authTimer;
    QObject::connect(authTimer, &QTimer::timeout, &app, [&]() {
        if (!runtime->client.groupAuthState().authenticated) {
            return;
        }
        authTimer->stop();
        const auto listed = runtime->client.requestGroupClients();
        qInfo().noquote() << "group client list requested result="
                          << QString::fromStdString(statusName(listed.status))
                          << "groupId=" << runtime->client.groupAuthState().groupId;
    });
    authTimer->start(20);

    installStopWatcher(app);
    return app.exec();
}

int runBroadcastSend(QCoreApplication& app, QCommandLineParser& parser) {
    const QString defaultDir = dataDirectory();
    const QString broker = optionValue(parser, "broker",
                                       "SHAREPANEL_MQTT_BROKER", {});
    if (broker.isEmpty()) {
        qCritical() << "broadcast-send requires --broker";
        return 2;
    }
    const QString topic = optionValue(parser, "mqtt-topic",
                                      "SHAREPANEL_MQTT_TOPIC",
                                      QStringLiteral("sharepanel/mqtt"));
    const QString subscribeTopic = optionValue(parser, "mqtt-subscribe-topic",
                                               "SHAREPANEL_MQTT_SUBSCRIBE_TOPIC",
                                               topic);
    const QString account = optionValue(parser, "group-account",
                                        "SHAREPANEL_GROUP",
                                        QStringLiteral("admin1"));
    const QString password = optionValue(parser, "group-password",
                                         "SHAREPANEL_GROUP_PASSWORD",
                                         QStringLiteral("secret"));
    const QString guid = optionValue(parser, "guid", "SHAREPANEL_GUID",
                                     QStringLiteral("guid-node-sender"));
    const QString name = optionValue(parser, "name", "SHAREPANEL_NAME",
                                     QStringLiteral("SharePanel Sender"));
    const std::uint32_t fixedGroupId = optionUInt(parser, "group-id",
                                                  "SHAREPANEL_GROUP_ID", 0);
    const QString file = optionValue(parser, "file", "SHAREPANEL_FILE", {});
    const QString remotePath = optionValue(parser, "remote-path",
                                           "SHAREPANEL_REMOTE_PATH", {});
    if (file.isEmpty()) {
        qCritical() << "broadcast-send requires --file";
        return 2;
    }
    if (fixedGroupId == 0 && account.isEmpty()) {
        qCritical() << "broadcast-send requires --group-id or group credentials";
        return 2;
    }

    QString clientAccount;
    QString clientPassword;
    QString loginError;
    if (!prepareClientLogin(parser, account, fixedGroupId, guid, name, password,
                            &clientAccount, &clientPassword, &loginError)) {
        qCritical().noquote() << "prepare client account failed:" << loginError;
        return 2;
    }

    const auto profile = makeGroupClient(clientAccount, clientPassword, guid, name);
    auto mqttOptions = makeMqttOptions(broker, topic, subscribeTopic, profile);
    MqttHandle mqtt;
    auto result = SharePanelSdk::connectMqttClient(mqttOptions, &mqtt);
    if (!result.ok()) {
        qCritical().noquote() << "connect MQTT failed:"
                              << QString::fromStdString(result.message);
        return 3;
    }

    filetransfer::MqttFileBroadcastOptions broadcastOptions;
    broadcastOptions.selfGuid = toStd(guid);
    broadcastOptions.groupId = fixedGroupId;
    broadcastOptions.topicPrefix = toStd(topic);
    broadcastOptions.chunkSize = optionUInt(parser, "chunk-size",
                                            "SHAREPANEL_CHUNK_SIZE",
                                            static_cast<std::uint32_t>(
                                                filetransfer::kDefaultChunkBytes));
    filetransfer::MqttFileBroadcast broadcaster(
        broadcastOptions,
        [&mqtt](const std::string& targetTopic, const Bytes& frame) {
            return mqtt.publishToTopic(targetTopic, frame);
        });

    int exitCode = 4;
    auto* publishTimer = new QTimer(&app);
    QObject::connect(publishTimer, &QTimer::timeout, &app, [&]() {
        std::uint32_t groupId = fixedGroupId;
        if (groupId == 0) {
            const auto state = mqtt.groupAuthState();
            if (!state.authenticated) {
                return;
            }
            groupId = state.groupId;
            broadcaster.setGroupId(groupId);
        }
        publishTimer->stop();
        std::string distributionId;
        const auto published = broadcaster.broadcastFile(
            toPath(file), toStd(remotePath), &distributionId);
        if (published.ok()) {
            qInfo().noquote() << "broadcast sent id="
                              << QString::fromStdString(distributionId)
                              << "groupId=" << groupId;
            exitCode = 0;
        } else {
            qCritical().noquote() << "broadcast failed:"
                                  << QString::fromStdString(published.message);
        }
        QTimer::singleShot(100, &app, &QCoreApplication::quit);
    });
    publishTimer->start(20);
    app.exec();
    return exitCode;
}

int runBroadcastReceive(QCoreApplication& app, QCommandLineParser& parser) {
    const QString broker = optionValue(parser, "broker",
                                       "SHAREPANEL_MQTT_BROKER", {});
    if (broker.isEmpty()) {
        qCritical() << "broadcast-receive requires --broker";
        return 2;
    }
    const QString topic = optionValue(parser, "mqtt-topic",
                                      "SHAREPANEL_MQTT_TOPIC",
                                      QStringLiteral("sharepanel/mqtt"));
    const QString subscribeTopic = optionValue(parser, "mqtt-subscribe-topic",
                                               "SHAREPANEL_MQTT_SUBSCRIBE_TOPIC",
                                               topic);
    const QString account = optionValue(parser, "group-account",
                                        "SHAREPANEL_GROUP",
                                        QStringLiteral("admin1"));
    const QString password = optionValue(parser, "group-password",
                                         "SHAREPANEL_GROUP_PASSWORD",
                                         QStringLiteral("secret"));
    const QString guid = optionValue(parser, "guid", "SHAREPANEL_GUID",
                                     QStringLiteral("guid-node-receiver"));
    const QString name = optionValue(parser, "name", "SHAREPANEL_NAME",
                                     QStringLiteral("SharePanel Receiver"));
    const std::uint32_t groupId = optionUInt(parser, "group-id",
                                             "SHAREPANEL_GROUP_ID", 0);
    if (groupId == 0 && account.isEmpty()) {
        qCritical() << "broadcast-receive requires --group-id or group credentials";
        return 2;
    }
    QString clientAccount;
    QString clientPassword;
    QString loginError;
    if (!prepareClientLogin(parser, account, groupId, guid, name, password,
                            &clientAccount, &clientPassword, &loginError)) {
        qCritical().noquote() << "prepare client account failed:" << loginError;
        return 2;
    }
    const QString incoming = optionValue(
        parser, "incoming-dir", "SHAREPANEL_INCOMING",
        dataDirectory() + QStringLiteral("/mqtt-incoming"));
    QDir().mkpath(incoming);

    const auto profile = makeGroupClient(clientAccount, clientPassword, guid, name);
    auto mqttOptions = makeMqttOptions(broker, topic, subscribeTopic, profile);
    MqttHandle mqtt;
    auto result = SharePanelSdk::connectMqttClient(mqttOptions, &mqtt);
    if (!result.ok()) {
        qCritical().noquote() << "connect MQTT failed:"
                              << QString::fromStdString(result.message);
        return 3;
    }

    filetransfer::MqttFileBroadcastOptions broadcastOptions;
    broadcastOptions.selfGuid = toStd(guid);
    broadcastOptions.groupId = groupId;
    broadcastOptions.topicPrefix = toStd(topic);
    broadcastOptions.incomingDirectory = toPath(incoming);
    broadcastOptions.groupState = [&mqtt]() { return mqtt.groupAuthState(); };
    filetransfer::MqttFileBroadcast receiver(
        broadcastOptions,
        [&mqtt](const std::string& targetTopic, const Bytes& frame) {
            return mqtt.publishToTopic(targetTopic, frame);
        });
    receiver.setEventHandler([](const filetransfer::FileTransferEvent& event) {
        qInfo().noquote() << "broadcast event type="
                          << static_cast<int>(event.type)
                          << "id=" << QString::fromStdString(event.transferId)
                          << "bytes=" << event.transferredBytes << "/"
                          << event.totalSize
                          << "error=" << QString::fromStdString(event.message);
    });
    mqtt.setTopicDataHandler(
        [&receiver](const std::string& targetTopic, const Bytes& frame) {
            std::string error;
            if (!receiver.handleFrame(targetTopic, frame, &error)) {
                return false;
            }
            if (!error.empty()) {
                qWarning().noquote() << "drop broadcast frame:"
                                     << QString::fromStdString(error);
            }
            return true;
        });

    qInfo().noquote() << "mqtt broadcast receiver ready topic=" << topic
                      << "incoming=" << incoming;
    installStopWatcher(app);
    return app.exec();
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("SharePanel"));
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-node"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));
    installStopSignalHandlers();

    QCommandLineParser parser;
    configureParser(&parser);
    parser.process(app);

    const QString mode = optionValue(parser, "mode", "SHAREPANEL_MODE",
                                     QStringLiteral("server"));
    if (mode == QStringLiteral("server")) {
        return runServer(app, parser);
    }
    if (mode == QStringLiteral("client")) {
        return runClient(app, parser);
    }
    if (mode == QStringLiteral("broadcast-send")) {
        return runBroadcastSend(app, parser);
    }
    if (mode == QStringLiteral("broadcast-receive")) {
        return runBroadcastReceive(app, parser);
    }

    qCritical().noquote() << "unknown mode:" << mode;
    return 1;
}
