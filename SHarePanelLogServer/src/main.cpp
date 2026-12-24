#include "SharePanel/Logging/UnifiedLog.h"
#include "SharePanel/Runtime/SoftwareWatchdog.h"
#include "SharePanel/Supervisor/SupervisorControl.h"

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
#include <QSet>
#include <QSharedPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <deque>
#include <functional>
#include <iostream>
#include <mutex>
#include <vector>

namespace {

constexpr qint64 kMaxHeaderBytes = 64 * 1024;
constexpr qint64 kMaxBodyBytes = 16 * 1024 * 1024;
constexpr std::size_t kMaxEntries = 50000;

struct Connection {
    explicit Connection(QTcpSocket* socketValue) : socket(socketValue) {}
    QTcpSocket* socket = nullptr;
    QByteArray buffer;
    QByteArray requestBody;
    QString method;
    QString target;
    QHash<QString, QString> headers;
    bool headersParsed = false;
    bool finished = false;
};
using ConnectionPtr = QSharedPointer<Connection>;

bool isAllowedPeer(const QHostAddress& address) {
    if (address.isLoopback()) return true;
    QHostAddress ipv4 = address;
    if (ipv4.protocol() == QAbstractSocket::IPv6Protocol) {
        const QHostAddress mapped(ipv4.toIPv4Address());
        if (mapped.protocol() == QAbstractSocket::IPv4Protocol) ipv4 = mapped;
    }
    if (ipv4.protocol() != QAbstractSocket::IPv4Protocol) return false;
    const quint32 ip = ipv4.toIPv4Address();
    const quint8 a = static_cast<quint8>(ip >> 24);
    const quint8 b = static_cast<quint8>(ip >> 16);
    if (a == 10) return true;
    if (a == 172 && b >= 16 && b <= 31) return true;
    if (a == 192 && b == 168) return true;
    return false;
}

QString safeDirName(QString name) {
    name = name.trimmed();
    QString result;
    for (const QChar& c : name) {
        result += (c.isLetterOrNumber() || c == QLatin1Char('-') || c == QLatin1Char('_'))
                      ? c
                      : QLatin1Char('_');
    }
    return result.isEmpty() ? QStringLiteral("unknown") : result.left(96);
}

QByteArray pageHtml() {
    return QByteArrayLiteral(R"HTML(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>SharePanel 日志服务器</title>
<style>
:root{color-scheme:dark}
*{box-sizing:border-box}
body{margin:0;background:#0f141a;color:#dde3e8;font:14px/1.5 system-ui,-apple-system,"Segoe UI",sans-serif}
header{display:flex;align-items:center;justify-content:space-between;padding:14px 22px;background:#151c24;border-bottom:1px solid #26303b}
header h1{margin:0;font-size:18px}.sub{color:#7a8894;font-size:12px;margin-left:10px}
main{max-width:1600px;margin:0 auto;padding:18px}
section{background:#161d25;border:1px solid #232c37;border-radius:10px;padding:16px;margin-bottom:16px}
.cards{display:flex;flex-wrap:wrap;gap:10px;margin-bottom:14px}
.card{background:#121920;border:1px solid #232c37;border-radius:8px;padding:10px 16px;min-width:150px}
.card .k{color:#9fb0bd;font-size:12px}.card .v{font:600 20px ui-monospace,monospace;margin-top:2px;color:#4ade80}
.toolbar{display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin-bottom:12px}
input,select,button{padding:7px 10px;border:1px solid #2b3948;border-radius:6px;background:#0f151c;color:#dde3e8;font-size:13px}
button{cursor:pointer;background:#3b82f6;border:0;font-weight:600}
button.ghost{background:#26303b;color:#c7d3dd}
table{width:100%;border-collapse:collapse;background:#121920;border-radius:8px;overflow:hidden}
th,td{padding:7px 10px;text-align:left;border-bottom:1px solid #232c37;font-size:12px;vertical-align:top}
th{color:#9fb0bd;background:#18212b;white-space:nowrap}
code{font:12px ui-monospace,monospace;color:#a8c4dc;word-break:break-all}
.t{display:inline-block;padding:1px 7px;border-radius:999px;font-weight:600;font-size:11px}
.t-info{background:#123524;color:#4ade80}.t-warn{background:#3a2f14;color:#fbbf24}
.t-error{background:#3a1d1d;color:#f87171}.t-debug{background:#26303b;color:#9fb0bd}
.t-audit{background:#172a44;color:#60a5fa}
.muted{color:#7a8894;font-size:12px}
</style></head><body>
<header><div><h1>SharePanel 日志服务器</h1><span class="sub" id="endpoint">统一日志管理 · unified-log-v1</span></div>
<div><button id="refreshBtn" type="button">刷新</button></div></header>
<main>
<section>
  <div class="cards" id="summary"></div>
  <div class="toolbar">
    <label class="muted">自动刷新 <input type="checkbox" id="autoRefresh" checked></label>
    <label class="muted">日期 <select id="dateFilter"><option value="">全部日期</option></select></label>
    <button id="todayBtn" class="ghost" type="button">今天</button>
    <button id="allDatesBtn" class="ghost" type="button">全部日期</button>
    <select id="serverFilter"><option value="">全部服务器</option></select>
    <select id="typeFilter"><option value="">全部类型</option><option>INFO</option><option>WARN</option><option>ERROR</option><option>DEBUG</option><option>AUDIT</option></select>
    <input id="eventFilter" placeholder="事件筛选，如 start / client.online" style="width:240px">
    <input id="keyword" placeholder="消息内容关键字" style="width:260px">
    <select id="limit"><option value="100">100 条</option><option value="300" selected>300 条</option><option value="1000">1000 条</option><option value="0">全部</option></select>
    <span class="muted" id="updatedAt"></span>
  </div>
  <div style="overflow-x:auto"><table>
    <thead><tr><th>时间</th><th>服务器</th><th>消息对象</th><th>事件</th><th>消息类型</th><th>消息内容</th></tr></thead>
    <tbody id="rows"><tr><td colspan="6" class="muted">加载中...</td></tr></tbody>
  </table></div>
</section>
</main>
<script>
function esc(s){return String(s===undefined||s===null?'':s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
function q(url){return fetch(url,{cache:'no-store'}).then(r=>r.json());}
async function refresh(){
  var srv=document.getElementById('serverFilter').value;
  var typ=document.getElementById('typeFilter').value;
  var ev=document.getElementById('eventFilter').value.trim();
  var kw=document.getElementById('keyword').value.trim();
  var lim=document.getElementById('limit').value;
  var day=document.getElementById('dateFilter').value;
  var p=new URLSearchParams({limit:lim});
  if(day)p.set('date',day);
  if(srv)p.set('server',srv); if(typ)p.set('type',typ); if(ev)p.set('event',ev); if(kw)p.set('keyword',kw);
  try{
    var st=await q('/api/state');
    var data=await q('/api/logs?'+p.toString());
    document.getElementById('endpoint').textContent='统一日志管理 · '+st.displayName+' · 存储 '+st.storageDir+' · 日期 '+(day||'全部');
    document.getElementById('summary').innerHTML=
      '<div class="card"><div class="k">日志总数</div><div class="v">'+st.logCount+'</div></div>'+
      '<div class="card"><div class="k">上报服务器</div><div class="v">'+st.serverCount+'</div></div>'+
      '<div class="card"><div class="k">当前结果</div><div class="v">'+(data.entries||[]).length+'</div></div>'+
      '<div class="card"><div class="k">HTTP 端口</div><div class="v">'+st.httpPort+'</div></div>';
    var sel=document.getElementById('serverFilter'), prev=sel.value;
    sel.innerHTML='<option value="">全部服务器</option>'+(st.servers||[]).map(x=>'<option value="'+esc(x.server)+'">'+esc(x.server)+' ('+x.count+')</option>').join('');
    sel.value=prev;
    var dateSel=document.getElementById('dateFilter'), prevDate=dateSel.value;
    dateSel.innerHTML='<option value="">全部日期</option>'+(st.dates||[]).map(d=>'<option value="'+esc(d)+'">'+esc(d)+'</option>').join('');
    dateSel.value=prevDate;
    var list=data.entries||[];
    document.getElementById('rows').innerHTML=list.length?list.map(function(e){
      return '<tr><td><code>'+esc(e.timestamp)+'</code></td><td><b>'+esc(e.server)+'</b></td>'+
        '<td>'+(e.object?'<code>'+esc(e.object)+'</code>':'<span class="muted">-</span>')+'</td>'+
        '<td><code>'+esc(e.event)+'</code></td>'+
        '<td><span class="t t-'+esc(String(e.type||'INFO').toLowerCase())+'">'+esc(e.type||'INFO')+'</span></td>'+
        '<td>'+esc(e.message)+'</td></tr>';
    }).join(''):'<tr><td colspan="6" class="muted">暂无匹配日志</td></tr>';
    document.getElementById('updatedAt').textContent='更新于 '+new Date().toLocaleTimeString();
  }catch(e){document.getElementById('rows').innerHTML='<tr><td colspan="6" class="muted">加载失败: '+esc(e.message)+'</td></tr>';}
}
setInterval(function(){if(document.getElementById('autoRefresh').checked)refresh();},2000);
document.getElementById('refreshBtn').onclick=refresh;
function todayString(){var d=new Date();return d.getFullYear()+'-'+String(d.getMonth()+1).padStart(2,'0')+'-'+String(d.getDate()).padStart(2,'0');}
document.getElementById('todayBtn').onclick=function(){document.getElementById('dateFilter').value=todayString();refresh();};
document.getElementById('allDatesBtn').onclick=function(){document.getElementById('dateFilter').value='';refresh();};
['dateFilter','serverFilter','typeFilter','eventFilter','keyword','limit'].forEach(function(id){
  document.getElementById(id).addEventListener('change',refresh);
});
refresh();
</script></body></html>)HTML");
}

class LogServer final : public QTcpServer {
public:
    LogServer(QString storageDir, quint16 port, QObject* parent = nullptr)
        : QTcpServer(parent), storageDir_(std::move(storageDir)), port_(port) {
        QDir().mkpath(storageDir_);
    }

    std::size_t logCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

    QJsonObject stateJson() const {
        const QStringList dates = availableDates();
        std::lock_guard<std::mutex> lock(mutex_);
        QJsonArray servers;
        for (auto it = counts_.constBegin(); it != counts_.constEnd(); ++it) {
            servers.append(QJsonObject{{QStringLiteral("server"), it.key()},
                                       {QStringLiteral("count"), static_cast<qint64>(it.value())}});
        }
        QJsonArray dateArray;
        for (const QString& date : dates) dateArray.append(date);
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("displayName"), QStringLiteral("日志服务器")},
                           {QStringLiteral("format"), QStringLiteral("unified-log-v1")},
                           {QStringLiteral("httpPort"), port_},
                           {QStringLiteral("storageDir"), storageDir_},
                           {QStringLiteral("logCount"), static_cast<qint64>(entries_.size())},
                           {QStringLiteral("serverCount"), counts_.size()},
                           {QStringLiteral("dates"), dateArray},
                           {QStringLiteral("servers"), servers}};
    }

protected:
    void incomingConnection(qintptr descriptor) override {
        auto* socket = new QTcpSocket(this);
        if (!socket->setSocketDescriptor(descriptor)) {
            socket->deleteLater();
            return;
        }
        auto connection = QSharedPointer<Connection>::create(socket);
        connect(socket, &QTcpSocket::readyRead, this, [this, connection]() {
            onReadyRead(connection);
        });
        connect(socket, &QTcpSocket::disconnected, this, [this, connection]() {
            connections_.remove(connection->socket);
            connection->socket->deleteLater();
        });
        connections_.insert(socket, connection);
        if (!isAllowedPeer(socket->peerAddress())) {
            send(connection, 403, "text/plain; charset=utf-8", "Forbidden");
            connection->socket->disconnectFromHost();
        }
    }

private:
    void onReadyRead(const ConnectionPtr& connection) {
        if (connection->finished) return;
        connection->buffer += connection->socket->readAll();
        if (!connection->headersParsed) {
            const int index = connection->buffer.indexOf("\r\n\r\n");
            if (index < 0) {
                if (connection->buffer.size() > kMaxHeaderBytes) {
                    send(connection, 431, "text/plain; charset=utf-8", "Headers too large");
                    connection->finished = true;
                    connection->socket->disconnectFromHost();
                }
                return;
            }
            const QByteArray head = connection->buffer.left(index);
            connection->buffer.remove(0, index + 4);
            QList<QByteArray> lines = head.split('\n');
            for (QByteArray& line : lines) {
                if (line.endsWith('\r')) line.chop(1);
            }
            if (lines.isEmpty()) {
                send(connection, 400, "text/plain; charset=utf-8", "Bad request");
                connection->finished = true;
                return;
            }
            const QList<QByteArray> request = lines.first().split(' ');
            if (request.size() < 2) {
                send(connection, 400, "text/plain; charset=utf-8", "Bad request");
                connection->finished = true;
                return;
            }
            connection->method = QString::fromUtf8(request.at(0));
            connection->target = QString::fromUtf8(request.at(1));
            for (int i = 1; i < lines.size(); ++i) {
                const int colon = lines.at(i).indexOf(':');
                if (colon > 0) {
                    connection->headers.insert(
                        QString::fromUtf8(lines.at(i).left(colon)).trimmed(),
                        QString::fromUtf8(lines.at(i).mid(colon + 1)).trimmed());
                }
            }
            connection->headersParsed = true;
        }

        bool lengthOk = false;
        const qint64 contentLength = connection->headers.value(QStringLiteral("Content-Length"))
                                         .toLongLong(&lengthOk);
        if (lengthOk && contentLength > kMaxBodyBytes) {
            send(connection, 413, "text/plain; charset=utf-8", "Payload too large");
            connection->finished = true;
            connection->socket->disconnectFromHost();
            return;
        }
        connection->requestBody += connection->buffer;
        connection->buffer.clear();
        if (lengthOk && connection->requestBody.size() < contentLength) return;

        connection->finished = true;
        const QUrl url(connection->target);
        const QString path = url.path();
        if (connection->method == QLatin1String("GET")) {
            if (path == QLatin1String("/") || path == QLatin1String("/index.html")) {
                send(connection, 200, "text/html; charset=utf-8", pageHtml());
            } else if (path == QLatin1String("/api/state")) {
                sendJson(connection, 200, stateJson());
            } else if (path == QLatin1String("/api/servers")) {
                sendJson(connection, 200, stateJson());
            } else if (path == QLatin1String("/api/dates")) {
                QJsonArray dates;
                for (const QString& date : availableDates()) dates.append(date);
                sendJson(connection, 200, QJsonObject{{QStringLiteral("ok"), true},
                                                      {QStringLiteral("dates"), dates},
                                                      {QStringLiteral("count"), dates.size()}});
            } else if (path == QLatin1String("/api/health")) {
                sendJson(connection, 200, QJsonObject{{QStringLiteral("ok"), true},
                                                      {QStringLiteral("service"), QStringLiteral("sharepanel-log-server")},
                                                      {QStringLiteral("displayName"), QStringLiteral("日志服务器")}});
            } else if (path == QLatin1String("/api/logs")) {
                sendJson(connection, 200, queryLogs(QUrlQuery(url.query())));
            } else {
                sendJson(connection, 404, QJsonObject{{QStringLiteral("ok"), false},
                                                      {QStringLiteral("error"), QStringLiteral("not found")}});
            }
        } else if (connection->method == QLatin1String("POST") &&
                   path == QLatin1String("/api/ingest")) {
            handleIngest(connection);
        } else {
            sendJson(connection, 405, QJsonObject{{QStringLiteral("ok"), false},
                                                  {QStringLiteral("error"), QStringLiteral("method not allowed")}});
        }
        connection->socket->disconnectFromHost();
    }

    void handleIngest(const ConnectionPtr& connection) {
        QJsonParseError parseError{};
        const QJsonDocument doc = QJsonDocument::fromJson(connection->requestBody, &parseError);
        if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
            sendJson(connection, 400, QJsonObject{{QStringLiteral("ok"), false},
                                                  {QStringLiteral("error"), QStringLiteral("invalid JSON body")}});
            return;
        }
        QJsonArray input = doc.object().value(QStringLiteral("entries")).toArray();
        if (input.isEmpty() && doc.object().contains(QStringLiteral("message"))) {
            input.append(doc.object());
        }
        int accepted = 0;
        QHash<QString, QByteArray> fileBuffers;
        std::size_t total = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const QJsonValue& value : input) {
                if (!value.isObject()) continue;
                const QJsonObject raw = value.toObject();
                const QString server = raw.value(QStringLiteral("server")).toString().trimmed();
                const QString message = raw.value(QStringLiteral("message")).toString();
                if (server.isEmpty() || message.isEmpty()) continue;
                const QString timestamp = raw.value(QStringLiteral("timestamp")).toString();
                const QJsonObject entry = sc::logging::makeUnifiedLog(
                    server,
                    raw.value(QStringLiteral("event")).toString(),
                    raw.value(QStringLiteral("type")).toString(),
                    message,
                    raw.value(QStringLiteral("object")).toString(),
                    timestamp.isEmpty() ? sc::logging::unifiedLogTimestamp() : timestamp);
                storeEntry(entry, &fileBuffers);
                ++accepted;
            }
        }
        flushFiles(fileBuffers);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            total = entries_.size();
        }
        sendJson(connection, 200, QJsonObject{{QStringLiteral("ok"), true},
                                              {QStringLiteral("accepted"), accepted},
                                              {QStringLiteral("total"), static_cast<qint64>(total)}});
    }

    void storeEntry(const QJsonObject& entry, QHash<QString, QByteArray>* fileBuffers) {
        const QString server = entry.value(QStringLiteral("server")).toString();
        const QString timestamp = entry.value(QStringLiteral("timestamp")).toString();
        const QDateTime date = QDateTime::fromString(timestamp.left(10), QStringLiteral("yyyy-MM-dd"));
        const QString datePart = date.isValid() ? date.toString(QStringLiteral("yyyy-MM-dd"))
                                                : QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd"));
        const QString dir = QDir(storageDir_).filePath(safeDirName(server));
        QDir().mkpath(dir);
        const QString file = QDir(dir).filePath(QStringLiteral("%1.jsonl").arg(datePart));
        (*fileBuffers)[file] += QJsonDocument(entry).toJson(QJsonDocument::Compact) + '\n';

        entries_.push_back(entry);
        while (entries_.size() > kMaxEntries) entries_.pop_front();
        ++counts_[server];
    }

    static void flushFiles(const QHash<QString, QByteArray>& fileBuffers) {
        for (auto it = fileBuffers.constBegin(); it != fileBuffers.constEnd(); ++it) {
            QFile file(it.key());
            if (file.open(QIODevice::Append | QIODevice::Text)) {
                file.write(it.value());
                file.close();
            }
        }
    }

    // 日期列表来自按服务器分目录落盘的 <date>.jsonl 文件与内存缓冲。
    QStringList availableDates() const {
        QSet<QString> dates;
        const QDir root(storageDir_);
        for (const QString& serverDir : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QDir dir(root.filePath(serverDir));
            for (const QString& file : dir.entryList(QStringList() << QStringLiteral("*.jsonl"),
                                                     QDir::Files)) {
                const QString date = file.chopped(6);
                const QDateTime parsed = QDateTime::fromString(date, QStringLiteral("yyyy-MM-dd"));
                if (parsed.isValid() && parsed.toString(QStringLiteral("yyyy-MM-dd")) == date) {
                    dates.insert(date);
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& entry : entries_) {
                const QString date = entry.value(QStringLiteral("timestamp")).toString().left(10);
                const QDateTime parsed = QDateTime::fromString(date, QStringLiteral("yyyy-MM-dd"));
                if (parsed.isValid()) dates.insert(date);
            }
        }
        QStringList result = dates.values();
        std::sort(result.begin(), result.end(), std::greater<QString>());
        return result;
    }

    static bool matchesFilters(const QJsonObject& entry, const QString& server,
                               const QString& type, const QString& event,
                               const QString& keyword) {
        if (!server.isEmpty() &&
            entry.value(QStringLiteral("server")).toString() != server) return false;
        if (!type.isEmpty() &&
            entry.value(QStringLiteral("type")).toString().toUpper() != type) return false;
        if (!event.isEmpty() &&
            !entry.value(QStringLiteral("event")).toString().contains(event, Qt::CaseInsensitive)) return false;
        if (!keyword.isEmpty() &&
            !entry.value(QStringLiteral("message")).toString().contains(keyword, Qt::CaseInsensitive)) return false;
        return true;
    }

    QJsonObject queryLogs(const QUrlQuery& query) const {
        const QString date = query.queryItemValue(QStringLiteral("date")).trimmed();
        const QString server = query.queryItemValue(QStringLiteral("server"));
        const QString type = query.queryItemValue(QStringLiteral("type")).trimmed().toUpper();
        const QString event = query.queryItemValue(QStringLiteral("event")).trimmed();
        const QString keyword = query.queryItemValue(QStringLiteral("keyword"));
        bool limitOk = false;
        const int rawLimit = query.queryItemValue(QStringLiteral("limit")).toInt(&limitOk);
        // limit=0 表示不限制条数，便于查看某一天的全部日志。
        const bool unlimited = limitOk && rawLimit == 0;
        int limit = (!limitOk || rawLimit <= 0) ? 300 : std::min(rawLimit, 5000);

        const QDateTime parsedDate = QDateTime::fromString(date, QStringLiteral("yyyy-MM-dd"));
        const bool hasDate = parsedDate.isValid() &&
                             parsedDate.toString(QStringLiteral("yyyy-MM-dd")) == date;

        QJsonArray result;
        if (hasDate) {
            // 按日期从磁盘读取所有服务器的当天日志，保证覆盖内存环形缓冲之外的历史记录。
            struct DatedEntry {
                QString timestamp;
                QJsonObject entry;
            };
            std::vector<DatedEntry> rows;
            const QDir root(storageDir_);
            const QString targetDir = server.isEmpty() ? QString() : safeDirName(server);
            for (const QString& serverDir : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
                if (!targetDir.isEmpty() && serverDir != targetDir) continue;
                QFile file(QDir(root.filePath(serverDir)).filePath(date + QStringLiteral(".jsonl")));
                if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) continue;
                while (!file.atEnd()) {
                    const QByteArray line = file.readLine().trimmed();
                    if (line.isEmpty()) continue;
                    QJsonParseError parseError;
                    const QJsonDocument doc = QJsonDocument::fromJson(line, &parseError);
                    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) continue;
                    const QJsonObject entry = doc.object();
                    const QString timestamp = entry.value(QStringLiteral("timestamp")).toString();
                    if (!timestamp.startsWith(date)) continue;
                    if (!matchesFilters(entry, server, type, event, keyword)) continue;
                    rows.push_back({timestamp, entry});
                }
                file.close();
            }
            std::sort(rows.begin(), rows.end(),
                      [](const DatedEntry& a, const DatedEntry& b) { return a.timestamp > b.timestamp; });
            for (const auto& row : rows) {
                result.append(row.entry);
                if (!unlimited && result.size() >= limit) break;
            }
        } else {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
                const QJsonObject entry = *it;
                if (!matchesFilters(entry, server, type, event, keyword)) continue;
                result.append(entry);
                if (!unlimited && result.size() >= limit) break;
            }
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("format"), QStringLiteral("unified-log-v1")},
                           {QStringLiteral("date"), date},
                           {QStringLiteral("entries"), result},
                           {QStringLiteral("count"), result.size()}};
    }

    static void send(ConnectionPtr connection, int status, const QByteArray& contentType,
                     const QByteArray& body) {
        QByteArray head = "HTTP/1.1 " + QByteArray::number(status) + ' ' +
                          (status == 200 ? "OK" : "Error") + "\r\n";
        head += "Content-Type: " + contentType + "\r\n";
        head += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
        head += "Connection: close\r\n\r\n";
        connection->socket->write(head + body);
        connection->socket->flush();
    }

    static void sendJson(ConnectionPtr connection, int status, const QJsonObject& object) {
        send(connection, status, "application/json; charset=utf-8",
             QJsonDocument(object).toJson(QJsonDocument::Compact));
    }

    QString storageDir_;
    quint16 port_ = 19630;
    mutable std::mutex mutex_;
    std::deque<QJsonObject> entries_;
    QHash<QString, qint64> counts_;
    QHash<QTcpSocket*, ConnectionPtr> connections_;
};

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-log-server"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("SharePanel central log server"));
    parser.addHelpOption();
    parser.addVersionOption();
    sc::addSoftwareWatchdogOptions(parser);
    QCommandLineOption hostOption(QStringLiteral("host"), "HTTP bind address", "host", "0.0.0.0");
    QCommandLineOption portOption(QStringLiteral("port"), "HTTP port", "port", "19630");
    QCommandLineOption storageOption(QStringLiteral("storage-dir"), "Log storage directory", "path",
                                     QDir(QDir::homePath()).filePath(QStringLiteral("logs/sharepanel")));
    QCommandLineOption selfTestOption(QStringLiteral("self-test-ms"), "Self test duration in ms", "ms", "0");
    parser.addOption(hostOption);
    parser.addOption(portOption);
    parser.addOption(storageOption);
    parser.addOption(selfTestOption);
    parser.process(app);

    bool portOk = false;
    const quint16 port = static_cast<quint16>(parser.value(portOption).toUInt(&portOk));
    if (!portOk || port == 0) {
        std::cerr << "invalid HTTP port" << std::endl;
        return 1;
    }
    const QString host = parser.value(hostOption);
    LogServer server(parser.value(storageOption), port);
    if (!server.listen(QHostAddress(host), port)) {
        std::cerr << "failed to listen on " << host.toStdString() << ":" << port << std::endl;
        return 2;
    }
    std::cout << "LOG_SERVER_READY displayName=日志服务器 url=http://"
              << (host == QLatin1String("0.0.0.0") ? "127.0.0.1" : host).toStdString()
              << ":" << port << "/ storage=" << parser.value(storageOption).toStdString()
              << std::endl;
    sc::supervisor::SupervisorControl::attach(app);
    auto watchdog = sc::startSoftwareWatchdog(parser, QStringLiteral("日志服务器"), &app);

    const int selfTestMs = parser.value(selfTestOption).toInt();
    if (selfTestMs > 0) {
        QTimer::singleShot(selfTestMs, &app, &QCoreApplication::quit);
    }
    return app.exec();
}
