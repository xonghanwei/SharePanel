#include "control/GroupManagementWeb.h"

#include "control/GroupManagementLog.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>

#include <algorithm>

namespace spgs {

namespace {

QByteArray jsonBody(const QJsonObject& object) {
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

} // namespace

GroupManagementWeb::GroupManagementWeb(const WebConfig& config,
                                       const GroupServerRegistry* registry,
                                       const GroupServerConfig& serverConfig,
                                       QObject* parent)
    : sc::groupserver::GroupServerWebBase(
          GroupWorker::kIdentity, QStringLiteral("SharePanelGroupManagement"),
          QHostAddress(config.host), config.port, config.wsPort,
          1024 * 1024, parent),
      config_(config), registry_(registry), serverConfig_(serverConfig) {}

void GroupManagementWeb::onStarted() {
    GroupManagementLog::instance().append(
        QStringLiteral("INFO"), QStringLiteral("Web"),
        QStringLiteral("management console ready http=%1:%2 ws=%3 identity=%4")
            .arg(config_.host).arg(port()).arg(wsPort()).arg(identityName()));
}

QByteArray GroupManagementWeb::tickMessage() {
    QJsonObject tick;
    tick.insert(QStringLiteral("kind"), QStringLiteral("monitor.tick"));
    tick.insert(QStringLiteral("identity"), identityName());
    tick.insert(QStringLiteral("time"),
                QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")));
    tick.insert(QStringLiteral("state"), stateJson());
    tick.insert(QStringLiteral("groups"), registry_ ? registry_->statuses() : QJsonArray{});
    return jsonBody(tick);
}

QJsonObject GroupManagementWeb::stateJson() const {
    QJsonObject object;
    object.insert(QStringLiteral("displayName"), QStringLiteral("分组通讯转接服务器"));
    object.insert(QStringLiteral("identity"), identityName());
    object.insert(QStringLiteral("instanceName"), serverConfig_.instanceName);
    object.insert(QStringLiteral("groups"), registry_ ? registry_->groupCount() : 0);
    object.insert(QStringLiteral("ready"), registry_ ? registry_->readyCount() : 0);
    object.insert(QStringLiteral("maxGroups"), static_cast<qint64>(serverConfig_.maxGroups));
    object.insert(QStringLiteral("webPort"), port());
    object.insert(QStringLiteral("wsPort"), wsPort());
    object.insert(QStringLiteral("configPath"), serverConfig_.sourcePath);
    object.insert(QStringLiteral("uiEnabled"), serverConfig_.ui.enabled);
    return object;
}

QJsonObject GroupManagementWeb::configJson() const {
    QJsonObject root;
    root.insert(QStringLiteral("identity"), identityName());
    root.insert(QStringLiteral("instanceName"), serverConfig_.instanceName);
    root.insert(QStringLiteral("maxGroups"), static_cast<qint64>(serverConfig_.maxGroups));
    root.insert(QStringLiteral("sourcePath"), serverConfig_.sourcePath);
    QJsonObject web;
    web.insert(QStringLiteral("host"), serverConfig_.web.host);
    web.insert(QStringLiteral("port"), serverConfig_.web.port);
    web.insert(QStringLiteral("wsPort"), serverConfig_.web.wsPort);
    root.insert(QStringLiteral("web"), web);
    QJsonObject ui;
    ui.insert(QStringLiteral("enabled"), serverConfig_.ui.enabled);
    ui.insert(QStringLiteral("port"), serverConfig_.ui.port);
    root.insert(QStringLiteral("ui"), ui);
    QJsonArray groups;
    for (const GroupConfig& group : serverConfig_.groups) {
        QJsonObject item;
        item.insert(QStringLiteral("groupId"), static_cast<qint64>(group.groupId));
        item.insert(QStringLiteral("name"), group.name);
        item.insert(QStringLiteral("clientPort"), group.clientPort);
        item.insert(QStringLiteral("dispatchToken"), group.dispatchToken);
        item.insert(QStringLiteral("dbDriver"), group.database.driver);
        item.insert(QStringLiteral("db"), group.database.driver == QLatin1String("sqlite")
                                              ? group.database.sqlitePath
                                              : group.database.pgDatabase);
        item.insert(QStringLiteral("uplink"), group.uplinkEnabled());
        item.insert(QStringLiteral("managementPromotion"), group.managementPromotion());
        item.insert(QStringLiteral("centerHost"), group.uplink.host);
        item.insert(QStringLiteral("centerPort"), group.uplink.port);
        item.insert(QStringLiteral("centerAccount"), group.uplink.account);
        item.insert(QStringLiteral("centerGuid"), group.uplink.guid);
        item.insert(QStringLiteral("centerPassword"), QStringLiteral("***"));
        item.insert(QStringLiteral("clientHost"), group.uplink.clientHost);
        item.insert(QStringLiteral("maxClients"), static_cast<qint64>(group.maxClients));
        groups.append(item);
    }
    root.insert(QStringLiteral("groups"), groups);
    return root;
}

sc::groupserver::GroupServerHttpResponse GroupManagementWeb::handleRequest(
    const sc::groupserver::GroupServerHttpRequest& request) {
    using Response = sc::groupserver::GroupServerHttpResponse;
    const QByteArray& method = request.method;
    const QString& path = request.path;

    if (method == "GET" && (path == QLatin1String("/") ||
                            path == QLatin1String("/index.html"))) {
        return Response{200, "OK", "text/html; charset=utf-8", renderPage()};
    }
    if (method == "GET" && path == QLatin1String("/api/state")) {
        return Response{200, "OK", "application/json; charset=utf-8",
                        jsonBody(stateJson())};
    }
    if (method == "GET" && path == QLatin1String("/api/groups")) {
        return Response{200, "OK", "application/json; charset=utf-8",
                        QJsonDocument(registry_ ? registry_->statuses()
                                                : QJsonArray{})
                            .toJson(QJsonDocument::Compact)};
    }
    if (method == "GET" && path == QLatin1String("/api/config")) {
        return Response{200, "OK", "application/json; charset=utf-8",
                        jsonBody(configJson())};
    }
    return Response{404, "Not Found", "text/plain; charset=utf-8", "Not Found"};
}

QByteArray GroupManagementWeb::renderPage() const {
    static const char* kPage = R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>SharePanel 分组通讯转接服务器 · 其他客户端域</title>
<style>
:root{--bg:#0f141c;--panel:#18202c;--panel2:#1e2836;--line:#2b3849;--text:#e6edf5;--muted:#93a4b8;--ok:#35d07f;--warn:#f4b740;--err:#f36c6c;--accent:#4ea3ff}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--text);font:13px/1.5 "Segoe UI","Microsoft YaHei",sans-serif}
header{min-height:52px;padding:8px 16px;background:var(--panel);border-bottom:1px solid var(--line);display:flex;align-items:center;justify-content:space-between;flex-wrap:wrap;gap:8px}
header h1{font-size:16px;margin:0;display:flex;align-items:center;gap:10px}
.badge{display:inline-block;padding:2px 8px;border-radius:10px;background:var(--panel2);border:1px solid var(--line);color:var(--muted);white-space:nowrap;font-size:12px}
.badge.ok{color:var(--ok);border-color:#1f5c3d}
.badge.err{color:var(--err);border-color:#6b2d2d}
button{background:var(--panel2);color:var(--text);border:1px solid var(--line);border-radius:5px;padding:5px 12px;cursor:pointer;white-space:nowrap}
button:hover{border-color:var(--accent)}
.layout{display:grid;grid-template-columns:250px minmax(420px,1fr) 340px;gap:10px;padding:10px;height:calc(100vh - 52px)}
@media(max-width:1100px){.layout{grid-template-columns:1fr;height:auto}}
.panel{background:var(--panel);border:1px solid var(--line);border-radius:8px;display:flex;flex-direction:column;min-height:0;overflow:hidden}
.panel h2{font-size:13px;margin:0;padding:10px 12px;border-bottom:1px solid var(--line);color:var(--muted);display:flex;justify-content:space-between;align-items:center;white-space:nowrap}
.scroll{overflow:auto;padding:8px;flex:1}
.group-item{padding:8px 10px;border:1px solid var(--line);border-radius:6px;margin-bottom:6px;background:var(--panel2);cursor:pointer}
.group-item.active{border-color:var(--accent)}
.group-item .title{display:flex;justify-content:space-between;align-items:center;gap:6px}
.group-item .meta{color:var(--muted);font-size:11px;margin-top:3px}
table{width:100%;border-collapse:collapse;font-size:12px}
th,td{border-bottom:1px solid var(--line);padding:7px 8px;text-align:left;vertical-align:top;word-break:break-all}
th{color:var(--muted);width:140px;font-weight:500}
.log{font:11px/1.55 Consolas,"Courier New",monospace;white-space:pre-wrap;word-break:break-word}
.log .INFO{color:#9fd3ff}.log .WARN{color:var(--warn)}.log .ERROR{color:var(--err)}
.toolbar{display:flex;gap:8px;padding:8px 12px;border-top:1px solid var(--line);flex-wrap:wrap;align-items:center}
</style>
</head>
<body>
<header>
  <h1>SharePanel 分组通讯转接服务器 · 其他客户端域 <span class="badge" id="instance">__INSTANCE_NAME__</span></h1>
  <div style="display:flex;gap:6px;align-items:center;flex-wrap:wrap">
    <span class="badge" id="groups">groups=0/0</span>
    <span class="badge" id="ws">WS 连接中</span>
    <button onclick="refresh()">刷新</button>
  </div>
</header>
<div class="layout">
  <div class="panel">
    <h2>分组列表 <span class="badge" id="groupCount">0</span></h2>
    <div class="scroll" id="groupList"></div>
    <div class="toolbar"><span class="badge" id="configPath"></span></div>
  </div>
  <div class="panel">
    <h2>分组详情与运行状态</h2>
    <div class="scroll"><table id="detail"></table></div>
    <div class="toolbar">
      <button onclick="refresh()">重新加载</button>
      <span class="badge" id="uplinkSummary"></span>
    </div>
  </div>
  <div class="panel">
    <h2>日志查看</h2>
    <div class="scroll"><p style="padding:8px;color:var(--muted)">全部日志统一由日志服务器（19630）集中管理与按日期查询。</p></div>
  </div>
</div>
<script>
const WS_PORT=__WS_PORT__;
let selected=null, groups=[];
function esc(s){return String(s==null?'':s).replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]))}
function setText(id,t){const e=document.getElementById(id);if(e)e.textContent=t}
async function getJson(p){const r=await fetch(p,{cache:'no-store'});return r.json()}
function renderList(){
  const box=document.getElementById('groupList');
  box.innerHTML=groups.map(g=>{
    const ready=g.ready?'<span class="badge ok">READY</span>':'<span class="badge err">STOPPED</span>';
    return '<div class="group-item'+(selected===g.groupId?' active':'')+'" onclick="selectGroup('+g.groupId+')">'+
      '<div class="title"><b>'+esc(g.name)+' ('+g.groupId+')</b>'+ready+'</div>'+
      '<div class="meta">端口 '+g.clientPort+' · '+esc(g.dbDriver)+' · 上联 '+(g.uplinkEnabled?esc(g.centerHost)+':'+g.centerPort:'关闭')+'</div>'+
      '</div>';
  }).join('')||'<div class="badge">暂无分组</div>';
}
function selectGroup(id){selected=id;renderList();renderDetail()}
function renderDetail(){
  const g=groups.find(x=>x.groupId===selected)||groups[0];
  const table=document.getElementById('detail');
  if(!g){table.innerHTML='<tr><td>无分组配置</td></tr>';return}
  const s=g.stats||{};
  const rows=[
    ['分组 ID / 名称',g.groupId+' / '+esc(g.name)],
    ['运行状态',g.ready?'<span class="badge ok">READY</span>':'<span class="badge err">'+(esc(g.error)||'STOPPED')+'</span>'],
    ['成员接入端口',g.clientPort],
    ['调度令牌',esc(g.dispatchToken)],
    ['数据库',esc(g.dbDriver)+' : '+esc(g.db)],
    ['上层服务器',g.uplinkEnabled?esc(g.centerHost)+':'+g.centerPort+' ('+esc(g.centerAccount)+' / '+esc(g.centerGuid)+')':'关闭'],
    ['管理端提升',g.managementPromotion?'启用':'关闭'],
    ['上报客户端地址',esc(g.clientHost)],
    ['在线连接 / 成员',(s.clientCount||0)+' / '+(s.memberCount||0)+' (上限 '+(s.maxClientCount||0)+')'],
    ['上联状态',s.uplinkConnected?'<span class="badge ok">已连接</span>':'<span class="badge">未连接</span>'],
    ['组内投递 / 失败',(s.groupDeliveries||0)+' / '+(s.groupDeliveryFailures||0)],
    ['上联发布 / 拒绝 / 失败',(s.uplinkPublished||0)+' / '+(s.uplinkRejected||0)+' / '+(s.uplinkFailed||0)],
    ['启动时间',g.startedAtUs?new Date(g.startedAtUs/1000).toLocaleString():'-']
  ];
  table.innerHTML=rows.map(r=>'<tr><th>'+r[0]+'</th><td>'+r[1]+'</td></tr>').join('');
}
async function refresh(){
  try{
    const [state,gs]=await Promise.all([
      getJson('/api/state'),getJson('/api/groups')
    ]);
    groups=gs||[];
    if(selected===null&&groups.length)selected=groups[0].groupId;
    setText('instance',state.instanceName);
    setText('groups','groups='+state.ready+'/'+state.groups+' (上限 '+state.maxGroups+')');
    setText('groupCount',state.groups);
    setText('configPath',state.configPath||'');
    setText('uplinkSummary','web='+state.webPort+' ws='+state.wsPort+' ui='+(state.uiEnabled?'启用':'关闭'));
    renderList();renderDetail();
  }catch(e){setText('ws','API 错误: '+e.message)}
}
function connectWs(){
  const proto=location.protocol==='https:'?'wss:':'ws:';
  const ws=new WebSocket(proto+'//'+location.hostname+':'+WS_PORT+'/ws/monitor');
  ws.onopen=()=>setText('ws','WS 已连接');
  ws.onclose=()=>{setText('ws','WS 断开');setTimeout(connectWs,1500)};
  ws.onmessage=()=>refresh();
}
refresh();setInterval(refresh,3000);connectWs();
</script>
</body>
</html>
)HTML";
    QByteArray html(kPage);
    html.replace("__WS_PORT__", QByteArray::number(wsPort()));
    html.replace("__INSTANCE_NAME__", serverConfig_.instanceName.toUtf8());
    return html;
}

} // namespace spgs
