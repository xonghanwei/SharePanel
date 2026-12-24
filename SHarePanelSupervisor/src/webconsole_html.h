#pragma once

#include <QByteArray>

namespace spsup {
namespace webconsole {

inline QByteArray pageHtml() {
    return QByteArrayLiteral(R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>SharePanel 守护进程控制台</title>
<style>
:root{color-scheme:dark}
*{box-sizing:border-box}
body{margin:0;background:#0f141a;color:#dde3e8;font:14px/1.5 system-ui,-apple-system,"Segoe UI",sans-serif}
header{display:flex;align-items:center;justify-content:space-between;gap:12px;padding:14px 22px;background:#151c24;border-bottom:1px solid #26303b}
header h1{margin:0;font-size:18px;font-weight:600}
header .sub{color:#7a8894;font-size:12px;margin-left:10px}
main{max-width:1720px;margin:0 auto;padding:20px}
section{background:#161d25;border:1px solid #232c37;border-radius:10px;padding:18px;margin-bottom:18px}
section h2{margin:0 0 14px;font-size:16px}
.cards{display:flex;flex-wrap:wrap;gap:10px;margin-bottom:16px}
.card{background:#121920;border:1px solid #232c37;border-radius:8px;padding:10px 16px;min-width:140px}
.card .k{color:#9fb0bd;font-size:12px}
.card .v{font:600 20px ui-monospace,monospace;margin-top:2px}
.card .v.ok{color:#4ade80}.card .v.bad{color:#f87171}.card .v.idle{color:#fbbf24}
.toolbar{display:flex;gap:10px;align-items:center;flex-wrap:wrap;margin-bottom:14px}
button{padding:7px 13px;border:0;border-radius:6px;background:#3b82f6;color:#fff;font-weight:600;cursor:pointer;font-size:13px}
button:hover{filter:brightness(1.1)}
button.ghost{background:#26303b;color:#c7d3dd}
button.danger{background:#b93838}
button.mini{padding:4px 9px;font-size:12px}
button:disabled{opacity:.35;cursor:not-allowed}
select{padding:7px 10px;border:1px solid #2b3948;border-radius:6px;background:#0f151c;color:#dde3e8;font-size:13px}
.table-scroll{overflow-x:auto;border-radius:8px}
table{width:100%;min-width:1320px;border-collapse:collapse;background:#121920;border-radius:8px;overflow:hidden}
th,td{padding:9px 11px;text-align:left;border-bottom:1px solid #232c37;font-size:13px;vertical-align:middle}
th{color:#9fb0bd;font-weight:600;background:#18212b}
tr:last-child td{border-bottom:0}
tr.selected td{background:#1a2635}
code{font:12px ui-monospace,monospace;color:#9fb0bd;word-break:break-all}
.badge{display:inline-block;padding:2px 8px;border-radius:999px;font-size:12px;font-weight:600}
.badge.running{background:#123524;color:#4ade80}
.badge.stopped{background:#2b2414;color:#fbbf24}
.badge.other{background:#3a1d1d;color:#f87171}
.badge.healthy{background:#123524;color:#4ade80}
.badge.unknown{background:#26303b;color:#9fb0bd}
.badge.unhealthy{background:#3a1d1d;color:#f87171}
.actions{display:flex;gap:6px;white-space:nowrap}
.badge.online{background:#123524;color:#4ade80}
.badge.offline{background:#2b2414;color:#fbbf24}
.badge.online-bad{background:#3a1d1d;color:#f87171}
td:nth-child(13){min-width:440px}
a.web-link{color:#60a5fa;text-decoration:none}
a.web-link:hover{text-decoration:underline}
.log-box{max-height:320px;overflow:auto;background:#0b1016;border:1px solid #232c37;border-radius:8px;padding:10px 12px;font:12px/1.55 ui-monospace,monospace;white-space:pre-wrap;word-break:break-all}
.log-line{margin-bottom:2px}
.log-src{color:#60a5fa}
.log-type{font-weight:600;margin-right:4px}
.log-type.t-info{color:#60a5fa}.log-type.t-warn{color:#fbbf24}
.log-type.t-error{color:#f87171}.log-type.t-debug{color:#9fb0bd}
.log-type.t-audit{color:#4ade80}
.muted{color:#7a8894;font-size:12px}
#toast{position:fixed;top:66px;right:20px;z-index:10;display:flex;flex-direction:column;gap:8px}
.toast{padding:10px 14px;border-radius:6px;background:#1d4ed8;color:#fff;box-shadow:0 8px 24px #0008;max-width:420px}
.toast.error{background:#b93838}
label.inline{display:inline-flex;align-items:center;gap:6px;color:#9fb0bd;font-size:13px}
</style>
</head>
<body>
<header>
  <div><h1>SharePanel 守护进程控制台</h1><span class="sub" id="endpoint">SharePanel Supervisor</span></div>
  <div class="actions">
    <button id="showAllUiBtn" class="ghost" type="button">显示所有 UI</button>
    <button id="hideAllUiBtn" class="ghost" type="button">隐藏所有 UI</button>
    <button id="reloadBtn" class="ghost" type="button">重载配置</button>
    <button id="refreshBtn" type="button">刷新</button>
  </div>
</header>
<div id="toast"></div>
<main>
  <section>
    <div class="cards" id="summary"></div>
    <div class="toolbar">
      <label class="inline"><input type="checkbox" id="autoRefresh" checked> 自动刷新（2 秒）</label>
      <span class="muted" id="updatedAt"></span>
    </div>
    <div class="table-scroll">
    <table>
      <thead><tr>
        <th>中文名称</th><th>进程名</th><th>Web 地址</th><th>在线状态</th><th>状态</th><th>健康</th><th>PID</th>
        <th>启动时间 / 运行时长</th><th>重启</th><th>退出码</th>
        <th>探针 / 自启动</th><th>命令</th><th>操作</th>
      </tr></thead>
      <tbody id="processRows"><tr><td colspan="13" class="muted">加载中...</td></tr></tbody>
    </table>
    </div>
  </section>
</main>
<script>
var state = {processes:[]};
var selected = '';

function esc(s){
  return String(s === undefined || s === null ? '' : s).replace(/[&<>"']/g, function(c){
    return {'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c];
  });
}
function toast(msg, isError){
  var el = document.createElement('div');
  el.className = 'toast' + (isError ? ' error' : '');
  el.textContent = msg;
  document.getElementById('toast').appendChild(el);
  setTimeout(function(){ el.remove(); }, 3200);
}
async function api(url, options){
  options = options || {};
  var headers = {'Accept':'application/json'};
  var body;
  if(options.body !== undefined){
    headers['Content-Type'] = 'application/json';
    body = JSON.stringify(options.body);
  }
  var resp = await fetch(url, {method:options.method || 'GET', headers:headers, body:body});
  var json;
  try{ json = await resp.json(); }catch(e){ throw new Error('HTTP ' + resp.status); }
  if(!resp.ok || !json.ok){ throw new Error(json.error || ('HTTP ' + resp.status)); }
  return json;
}
function stateBadge(s){
  var cls = s === 'running' ? 'running' : (s === 'stopped' ? 'stopped' : 'other');
  var label = {running:'运行中', stopped:'已停止', starting:'启动中', stopping:'停止中',
               restarting:'重启中', restart_pending:'待重启', quarantined:'已隔离'}[s] || s;
  return '<span class="badge ' + cls + '" title="' + esc(s) + '">' + esc(label) + '</span>';
}
function healthBadge(h){
  var cls = h === 'healthy' ? 'healthy' : (h === 'unknown' ? 'unknown' : 'unhealthy');
  return '<span class="badge ' + cls + '">' + esc(h) + '</span>';
}
function onlineBadge(p){
  if(p.state === 'running'){
    if(p.health === 'unhealthy') return '<span class="badge online-bad">异常</span>';
    return '<span class="badge online">在线</span>';
  }
  return '<span class="badge offline">离线</span>';
}
function pad2(n){ return n < 10 ? '0' + n : '' + n; }
function formatStarted(ms){
  if(!ms) return '<span class="muted">-</span>';
  var d = new Date(ms);
  return esc(d.getFullYear() + '-' + pad2(d.getMonth()+1) + '-' + pad2(d.getDate()) + ' ' +
             pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds()));
}
function formatUptime(ms){
  if(!ms) return '';
  var sec = Math.max(0, Math.floor((Date.now() - ms) / 1000));
  var days = Math.floor(sec / 86400); sec -= days * 86400;
  var hours = Math.floor(sec / 3600); sec -= hours * 3600;
  var mins = Math.floor(sec / 60); sec -= mins * 60;
  return (days ? days + '天 ' : '') + hours + '小时 ' + mins + '分 ' + sec + '秒';
}
function renderSummary(){
  var ps = state.processes || [];
  var running = ps.filter(function(p){ return p.state === 'running'; }).length;
  var healthy = ps.filter(function(p){ return p.health === 'healthy'; }).length;
  var bad = ps.filter(function(p){ return p.state === 'stopped' || p.health === 'unhealthy' ||
    (p.state === 'running' && p.health === 'unknown' && p.probeType !== 'none'); }).length;
  var uiCapable = ps.filter(function(p){ return p.uiCapable; });
  var uiVisible = uiCapable.filter(function(p){ return p.uiVisible; }).length;
  var web = state.web || {};
  document.getElementById('endpoint').textContent =
    (state.displayName || '守护进程') + ' · Web ' + (web.host || '') + ':' + (web.port || '') +
    ' · 控制 socket ' + (state.socketName || '');
  document.getElementById('summary').innerHTML =
    '<div class="card"><div class="k">托管进程</div><div class="v">' + ps.length + '</div></div>' +
    '<div class="card"><div class="k">运行中</div><div class="v ok">' + running + '</div></div>' +
    '<div class="card"><div class="k">探针健康</div><div class="v ok">' + healthy + '</div></div>' +
    '<div class="card"><div class="k">停止 / 异常</div><div class="v ' + (bad ? 'bad' : 'idle') + '">' + bad + '</div></div>' +
    '<div class="card"><div class="k">UI 可见</div><div class="v ok">' + uiVisible + ' / ' + uiCapable.length + '</div></div>' +
    '<a class="card" href="http://' + esc(location.hostname) + ':19630/" target="_blank" style="text-decoration:none"><div class="k">日志查看</div><div class="v idle" style="font-size:12px">日志服务器 19630 ↗</div></a>';
  document.getElementById('updatedAt').textContent = '更新于 ' + new Date().toLocaleTimeString();
}
function renderRows(){
  var ps = state.processes || [];
  var html = ps.map(function(p){
    var running = p.state === 'running';
    var isRunningState = running || p.state === 'starting' || p.state === 'restarting' ||
      p.state === 'stopping' || p.state === 'restart_pending';
    var cmd = (p.command || '') + ' ' + (p.arguments || []).join(' ');
    var started = Number(p.startedAtMs) || 0;
    return '<tr data-name="' + esc(p.name) + '" class="' + (selected === p.name ? 'selected' : '') + '">' +
      '<td><b>' + esc(p.displayName || p.name) + '</b></td>' +
      '<td><code>' + esc(p.name) + '</code></td>' +
      '<td>' + (p.webUrl ? '<a class="web-link" href="' + esc(p.webUrl) + '" target="_blank">' + esc(p.webUrl) + '</a>' : '<span class="muted">-</span>') + '</td>' +
      '<td>' + onlineBadge(p) + '</td>' +
      '<td>' + stateBadge(p.state) + '</td>' +
      '<td>' + healthBadge(p.health) + '</td>' +
      '<td><code>' + esc(p.pid || '-') + '</code></td>' +
      '<td>' + formatStarted(started) +
        (started ? '<br><span class="muted">已运行 ' + esc(formatUptime(started)) + '</span>' : '') + '</td>' +
      '<td>' + esc(p.restarts) + '</td>' +
      '<td><code>' + esc(p.lastExitCode) + '</code></td>' +
        '<td><span class="muted">' + esc(p.probeType) + '</span> / ' + (p.autostart ? '自动' : '手动') +
          '<br><span class="muted">' + (p.shutdownCapable ? '退出指令通道已连接' : '退出指令通道未连接') + '</span>' +
          '<br>' + (p.uiCapable ? (p.uiVisible ? '<span class="badge running">UI 显示</span>' : '<span class="badge stopped">UI 隐藏</span>') : '<span class="muted">无桌面 UI</span>') + '</td>' +
      '<td><code title="' + esc(cmd) + '">' + esc(cmd.length > 72 ? cmd.slice(0,72) + '...' : cmd) + '</code></td>' +
      '<td><div class="actions">' +
        '<button class="mini" data-act="start" data-name="' + esc(p.name) + '"' + (isRunningState ? ' disabled' : '') + '>启动</button>' +
        '<button class="mini danger" data-act="shutdown" data-name="' + esc(p.name) + '"' + (!isRunningState ? ' disabled' : '') + '>退出(指令)</button>' +
        '<button class="mini ghost" data-act="restart" data-name="' + esc(p.name) + '">重启</button>' +
        '<button class="mini danger" data-act="kill" data-name="' + esc(p.name) + '"' + (!isRunningState ? ' disabled' : '') + '>强杀(kill)</button>' +
        '<button class="mini ghost" data-act="ui-show" data-name="' + esc(p.name) + '"' + (!isRunningState || !p.uiCapable || p.uiVisible ? ' disabled' : '') + '>显示 UI</button>' +
        '<button class="mini ghost" data-act="ui-hide" data-name="' + esc(p.name) + '"' + (!isRunningState || !p.uiCapable || !p.uiVisible ? ' disabled' : '') + '>隐藏 UI</button>' +
      '</div></td></tr>';
  }).join('');
  document.getElementById('processRows').innerHTML = html || '<tr><td colspan="13" class="muted">暂无托管进程</td></tr>';
  if(selected && !ps.some(function(p){ return p.name === selected; })){
    selected = ps.length ? ps[0].name : '';
  }else if(!selected && ps.length){
    selected = ps[0].name;
  }
}
async function refresh(){
  try{
    state = await api('/api/state');
    renderSummary();
    renderRows();
  }catch(e){ toast('刷新失败: ' + e.message, true); }
}
async function uiVisibility(visible, name){
  try{
    var body = {visible:visible};
    if(name) body.name = name;
    var reply = await api('/api/ui/visibility', {method:'POST', body:body});
    toast((name || '全部进程') + (visible ? ' 已通知显示 UI' : ' 已通知隐藏 UI') +
      '（下发 ' + (reply.commandCount || 0) + '）');
    await refresh();
  }catch(e){ toast('UI 显隐指令失败: ' + e.message, true); }
}
async function processAction(act, name){
  if(act === 'ui-show' || act === 'ui-hide'){
    await uiVisibility(act === 'ui-show', name);
    return;
  }
  try{
    await api('/api/process/' + act, {method:'POST', body:{name:name}});
    toast(name + ' ' + act + ' 已执行');
    await refresh();
  }catch(e){ toast(name + ' ' + act + ' 失败: ' + e.message, true); }
}
document.getElementById('showAllUiBtn').addEventListener('click', function(){ uiVisibility(true, ''); });
document.getElementById('hideAllUiBtn').addEventListener('click', function(){ uiVisibility(false, ''); });
document.getElementById('processRows').addEventListener('click', function(e){
  var btn = e.target.closest('button[data-act]');
  if(btn){ processAction(btn.dataset.act, btn.dataset.name); return; }
  var row = e.target.closest('tr[data-name]');
  if(row){ selected = row.dataset.name; renderRows(); }
});
document.getElementById('refreshBtn').addEventListener('click', refresh);
document.getElementById('reloadBtn').addEventListener('click', async function(){
  try{ await api('/api/reload', {method:'POST', body:{}}); toast('配置已重载'); await refresh(); }
  catch(e){ toast('重载失败: ' + e.message, true); }
});
refresh();
setInterval(function(){
  if(document.getElementById('autoRefresh').checked && document.visibilityState === 'visible'){
    refresh();
  }
}, 2000);
</script>
</body>
</html>
)HTML");
}

} // namespace webconsole
} // namespace spsup
