#pragma once

// 内嵌 Web 远程管理控制台（单文件，无外部依赖）：
//   目录树 / 文件预览 / 多根目录 / 上传下载 / 节点间推送拉取同步 / 在线终端列表。
static const char kPageHtml[] = R"HTML(<!doctype html>
<html lang="zh-CN"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>FileServer 控制台</title>
<style>
:root{color-scheme:dark;--bg:#0f141a;--panel:#161d25;--line:#232c37;--text:#dde3e8;--muted:#7a8894;--accent:#3b82f6;--ok:#4cd964;--bad:#ff6b6b}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--text);font:14px/1.5 -apple-system,"Segoe UI",Roboto,"Noto Sans SC",sans-serif;height:100vh;display:flex;flex-direction:column;overflow:hidden}
header{display:flex;align-items:center;gap:10px;padding:8px 14px;background:var(--panel);border-bottom:1px solid var(--line);flex:none}
header h1{font-size:15px;margin:0;font-weight:600;white-space:nowrap}
header .meta{font-size:12px;color:var(--muted)}
header .grow{flex:1}
header .self{display:flex;align-items:center;gap:6px;min-width:0}
header .self code{font-size:12px;color:#7cc4ff;letter-spacing:.4px;background:#0d1319;border:1px solid #26313d;border-radius:5px;padding:2px 6px}
header .self input{width:150px;padding:4px 7px;font-size:12px}
.badge{display:inline-block;min-width:16px;padding:0 4px;border-radius:9px;background:#2c3a4a;color:#cfe1f5;font-size:11px;text-align:center}
.badge.hot{background:var(--accent);color:#fff}
.badge.bad{background:#7a2b2b;color:#ffd9d9}
/* 热点悬停提示：把说明文字从界面上收进 tooltip，减少常驻提示 */
[data-tip]{position:relative}
[data-tip]:hover::after{content:attr(data-tip);position:absolute;left:0;top:calc(100% + 7px);z-index:70;
  width:max-content;max-width:280px;white-space:normal;text-align:left;line-height:1.45;
  background:#0b1117;border:1px solid #334152;border-radius:6px;padding:5px 8px;
  font-size:11px;color:#c9d6e2;box-shadow:0 8px 20px rgba(0,0,0,.45);pointer-events:none}
[data-tip]:hover::before{content:'';position:absolute;left:10px;top:calc(100% + 3px);z-index:70;
  border:4px solid transparent;border-bottom-color:#334152;pointer-events:none}
button{background:#222b36;color:var(--text);border:1px solid #334152;border-radius:6px;padding:5px 10px;font-size:13px;cursor:pointer}
button:hover{background:#2a3644}
button.primary{background:var(--accent);border-color:var(--accent);color:#fff}
button.danger{border-color:#5a2b2b;color:#ffb3b3}
button:disabled{opacity:.45;cursor:default}
input[type=text],select{background:#0d1319;color:var(--text);border:1px solid #334152;border-radius:6px;padding:6px 8px;font-size:13px;width:100%}
.wrap{display:grid;grid-template-columns:330px minmax(0,1fr);gap:0;flex:1;min-height:0}
.col{overflow:auto;padding:10px 12px}
.col.left{border-right:1px solid var(--line)}
.col.main{display:flex;flex-direction:column;overflow:hidden}
.filelist{flex:1;min-height:0;overflow:auto;border-top:1px solid var(--line)}
.peerHead{display:flex;align-items:center;gap:8px}
.peerHead h2{margin:14px 0 8px}
.peerHead .grow{flex:1}
.pullbar{display:flex;align-items:center;gap:8px;margin:0 0 8px}
.pullbar .meta{flex:1}
.pnode{border:1px solid #223040;border-radius:6px;margin-bottom:6px;overflow:hidden}
.pnode.off{opacity:.6}
.prow{display:flex;align-items:center;gap:6px;padding:5px 7px 2px;background:#161e27;cursor:default}
.prow .pname{font-size:13px;cursor:pointer;flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.prow .pip{margin-left:auto;font-size:11px;color:var(--muted)}
.prow .twisty{width:12px;color:var(--muted);cursor:pointer;flex:none}
.pmeta{font-size:10px;color:var(--muted);padding:0 7px 5px 25px;letter-spacing:.2px;background:#161e27;word-break:break-all}
.pbody{border-top:1px solid #223040;padding:4px 6px 6px}
.pcrumb{display:flex;align-items:center;gap:6px;margin:2px 0 4px}
.pfrow{display:flex;align-items:center;gap:6px;padding:2px 2px;font-size:12px;border-radius:4px;cursor:default}
.pfrow:hover{background:#1b242f}
.pfrow.sel{background:#1e2a3a}
.pfrow .nm{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.pfrow .nm.dir{color:#7cc4ff;cursor:pointer}
.pfrow .spacer{width:13px;display:inline-block}
.pfrow button{padding:1px 6px;font-size:11px}
.phead{display:flex;align-items:center;gap:6px;padding:3px 2px 5px;border-bottom:1px solid #223040;margin-bottom:3px}
.phead .pcount{flex:1;font-size:11px}
.phead button{padding:1px 6px;font-size:11px}
.pstatus{font-size:11px;color:var(--muted);max-width:96px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.pstatus.running{color:#7cc4ff}
.pstatus.done{color:#5ddc7c}
.pstatus.failed{color:#ff7b72}
.pstatus.queued{color:#c9a227}
.selfcard{border:1px solid #223040;border-radius:6px;padding:7px 8px;margin-top:2px;background:#141b23}
.selfrow{display:flex;align-items:center;gap:6px;margin:3px 0}
.selfrow .meta{width:60px;flex:none}
.selfrow code{font-size:12px;color:#7cc4ff;letter-spacing:.4px}
.selfrow input{flex:1;min-width:0;padding:3px 6px;font-size:12px}
.selfrow button{padding:1px 7px;font-size:11px}
.namestat{font-size:11px;color:var(--muted);max-width:110px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.namestat.bad{color:#ff7b72}
.psn{font-size:10px;color:var(--muted);letter-spacing:.3px}
h2{font-size:12px;letter-spacing:.06em;text-transform:uppercase;color:var(--muted);margin:14px 0 8px}
h2:first-child{margin-top:2px}
.toolbar{display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin-bottom:8px}
.crumb{font-size:12px;color:var(--muted);word-break:break-all;margin-bottom:8px}
table{width:100%;border-collapse:collapse}
td,th{padding:7px 6px;border-bottom:1px solid #1d2530;text-align:left;font-size:13px}
th{color:var(--muted);font-weight:500;font-size:12px}
td.name{word-break:break-all}
td.name a{color:var(--text);text-decoration:none}
td.name a.dir{color:#7cc4ff}
td.ops{white-space:nowrap;text-align:right}
td.ops button{padding:2px 7px;font-size:12px;margin-left:4px}
.size{color:var(--muted);font-size:12px;white-space:nowrap}
.empty{color:var(--muted);padding:16px 4px}
.preview{margin-top:14px;border-top:1px solid var(--line);padding-top:10px}
.preview h3{font-size:13px;margin:0 0 6px;font-weight:600;word-break:break-all}
.preview pre{background:#0b1117;border:1px solid #222b36;border-radius:8px;padding:10px;max-height:46vh;overflow:auto;white-space:pre-wrap;word-break:break-all;font:12px/1.55 ui-monospace,Consolas,monospace}
.preview img{max-width:100%;max-height:46vh;border-radius:8px;background:#0b1117}
.peer{border:1px solid var(--line);border-radius:8px;padding:8px 10px;margin-bottom:8px;background:#141b23}
.peer .top{display:flex;align-items:center;gap:7px}
.dot{width:8px;height:8px;border-radius:50%;background:#555;flex:none}
.dot.on{background:var(--ok);box-shadow:0 0 6px rgba(76,217,100,.7)}
.peer .nm{font-weight:600;flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.peer .info{font-size:11px;color:var(--muted);margin-top:3px;word-break:break-all}
.peer .acts{display:flex;flex-wrap:wrap;gap:6px;margin-top:7px}
.peer .acts button{padding:3px 8px;font-size:12px}
.seed{display:flex;align-items:center;gap:6px;font-size:12px;color:var(--muted);padding:3px 0}
.seed span{flex:1;word-break:break-all}
.seed .sinfo{font-size:11px;color:var(--muted);margin-top:2px}
.cloudcard{border:1px solid var(--line);border-radius:8px;padding:8px 10px;background:#141b23;margin-top:6px}
.crow{display:flex;align-items:center;gap:6px;margin:5px 0;flex-wrap:wrap}
.crow input:not([type=checkbox]){flex:1;min-width:72px;padding:3px 6px;font-size:11px}
.crow label{font-size:11px;color:var(--muted);display:flex;align-items:center;gap:4px}
.crow button{padding:2px 8px;font-size:11px}
.cloudproto{margin-top:6px;padding-top:6px;border-top:1px dashed #223040}
.cptitle{font-size:12px;color:#7cc4ff;margin-bottom:4px;display:flex;gap:6px;align-items:baseline}
.cstate{font-size:11px;color:var(--muted)}
.cstate.on{color:var(--ok)}
.transfer{border:1px solid var(--line);border-radius:8px;padding:8px 10px;margin-bottom:8px;background:#141b23}
.transfer .top{display:flex;gap:6px;align-items:baseline}
.transfer .t{flex:1;font-size:12px;word-break:break-all}
.transfer .st{font-size:11px;color:var(--muted);white-space:nowrap}
.transfer .st.ok{color:var(--ok)}
.transfer .st.bad{color:var(--bad)}
.bar{height:6px;background:#222b36;border-radius:3px;overflow:hidden;margin-top:6px}
.bar>i{display:block;height:100%;width:0;background:var(--accent);transition:width .15s}
.bar.ok>i{background:var(--ok)}
.bar.bad>i{background:var(--bad)}
.transfer .sub{font-size:11px;color:var(--muted);margin-top:4px;word-break:break-all}
.upload{border:1px solid var(--line);border-radius:8px;padding:7px 9px;margin-top:8px;font-size:12px}
.overlay{position:fixed;inset:0;background:rgba(0,0,0,.55);display:none;align-items:center;justify-content:center;z-index:20}
.overlay.show{display:flex}
.dialog{width:min(520px,92vw);background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:16px}
.dialog h3{margin:0 0 12px;font-size:15px}
.field{margin-bottom:10px}
.field label{display:block;font-size:12px;color:var(--muted);margin-bottom:4px}
.field .hint{font-size:11px;color:var(--muted);margin-top:3px}
.dialog .foot{display:flex;justify-content:flex-end;gap:8px;margin-top:14px}
.err{color:var(--bad);font-size:12px;margin-top:6px;word-break:break-all}
/* 日志停靠区：独立分区，不遮挡主操作区 */
.logdock{flex:none;height:200px;display:flex;flex-direction:column;background:var(--panel);border-top:1px solid var(--line)}
.logdock.collapsed{height:38px}
.logdock.collapsed .logbody{display:none}
.loghead{display:flex;align-items:center;gap:8px;padding:5px 12px;border-bottom:1px solid var(--line);flex:none}
.loghead button,.loghead select,.loghead input{padding:3px 8px;font-size:12px}
.loghead input[type=text]{background:#0d1319;border:1px solid #334152;border-radius:6px;color:var(--text)}
.logbody{flex:1;overflow:auto;padding:4px 12px 8px;font:12px/1.55 ui-monospace,Consolas,monospace}
.logline{display:flex;gap:8px;white-space:pre-wrap;word-break:break-all;padding:1px 0}
.logline .t{color:#5d6b78;flex:none}
.logline .lv{flex:none;width:44px;text-transform:uppercase}
.logline.info .lv{color:#6ea8fe}
.logline.warn .lv{color:#e0b64a}
.logline.error .lv{color:#ff7b72}
.logline.debug .lv{color:#7a8894}
.logline.warn{background:rgba(224,182,74,.06)}
.logline.error{background:rgba(255,123,114,.08)}
.logline em{color:#5d6b78;font-style:normal;flex:none}
.logline mark{background:#3a4a2a;color:#e8f5c8}
/* 任务抽屉：随时查看传输详情 */
.drawer{position:fixed;top:52px;right:0;bottom:0;width:360px;max-width:92vw;background:var(--panel);border-left:1px solid var(--line);box-shadow:-8px 0 24px rgba(0,0,0,.45);display:flex;flex-direction:column;transform:translateX(102%);transition:transform .18s ease;z-index:30}
.drawer.open{transform:translateX(0)}
.drawerhead{display:flex;align-items:center;gap:8px;padding:9px 12px;border-bottom:1px solid var(--line)}
.drawerhead .grow{flex:1}
.drawerhead button{padding:1px 8px}
.drawerbody{flex:1;overflow:auto;padding:10px 12px}
/* 浮动消息：传输进度/结果 */
.toasts{position:fixed;right:14px;bottom:calc(200px + 12px);display:flex;flex-direction:column;gap:8px;z-index:40;width:320px;max-width:calc(100vw - 28px)}
.logdock.collapsed ~ .toasts{bottom:calc(38px + 12px)}
.toast{background:#18212b;border:1px solid #2b3a4a;border-left:3px solid var(--accent);border-radius:8px;padding:8px 10px;box-shadow:0 8px 20px rgba(0,0,0,.45);font-size:12px;animation:toastIn .16s ease}
.toast.ok{border-left-color:var(--ok)}
.toast.bad{border-left-color:var(--bad)}
.toast .tt{display:flex;gap:6px;align-items:baseline}
.toast .tt b{flex:1;font-weight:500;word-break:break-all}
.toast .tt span{color:var(--muted);white-space:nowrap}
.toast .tbar{height:4px;background:#222b36;border-radius:2px;overflow:hidden;margin-top:6px}
.toast .tbar>i{display:block;height:100%;width:0;background:var(--accent);transition:width .2s}
.toast.ok .tbar>i{background:var(--ok)}
.toast.bad .tbar>i{background:var(--bad)}
.toast .tsub{color:var(--muted);margin-top:4px;word-break:break-all}
.toast .tacts{display:flex;gap:6px;margin-top:6px}
.toast .tacts button{padding:1px 7px;font-size:11px}
@keyframes toastIn{from{opacity:0;transform:translateY(6px)}to{opacity:1;transform:none}}
@media(max-width:1000px){
  .wrap{grid-template-columns:1fr;grid-template-rows:minmax(0,240px) minmax(0,1fr)}
  .col.left{border-right:0;border-bottom:1px solid var(--line)}
  header .self input{width:110px}
  header #nodeInfo{display:none}
  .logdock{height:150px}
  .toasts{bottom:calc(150px + 12px)}
}
</style></head><body>
<header>
  <h1>FileServer 控制台</h1>
  <div class="self">
    <code id="selfSn" title="节点唯一标识 SN（不可修改）">—</code>
    <button id="btnCopySn" title="复制 SN">复制</button>
    <input id="selfName" maxlength="32" placeholder="节点名称（自动保存）">
    <span class="namestat" id="nameStat"></span>
  <label class="meta" id="autostartWrap" style="display:none;gap:5px;align-items:center"
         data-tip="开机后由系统服务自动在后台启动（Windows 服务 / systemd 单元），需管理员权限">
    <input type="checkbox" id="autostart">开机自启<span class="namestat" id="autostartStat"></span>
  </label>
  </div>
  <span class="grow"></span>
  <button id="btnTasks" data-tip="查看全部传输任务与进度">任务 <span class="badge" id="taskBadge">0</span></button>
  <button id="btnLogs" data-tip="展开/收起底部运行日志面板">日志 <span class="badge" id="logBadge">0</span></button>
  <button id="btnRefresh" data-tip="重新加载节点状态、任务与日志">刷新</button>
  <span class="meta" id="clock"></span>
</header>
<div class="wrap">
  <div class="col left">
    <div class="peerHead">
      <h2 style="margin:2px 0 8px">终端节点 <span class="meta" id="peerCount"></span></h2>
      <span class="grow"></span>
      <button id="btnRefreshPeers" data-tip="重新探测并刷新在线终端">刷新</button>
    </div>
    <div class="pullbar">
      <span class="meta" id="pickInfo"></span>
      <button id="btnClearSel" disabled data-tip="清除全部勾选">清除</button>
      <button class="primary" id="btnPullSel" disabled
        data-tip="把已勾选的文件拉取到右侧当前目录（勾选时可按住 Ctrl 多选、Shift 连选）">拉取到当前目录</button>
    </div>
    <div id="peers"></div>
    <h2>种子节点（跨网段）</h2>
    <div id="seeds"></div>
    <div style="margin-top:6px;display:flex;gap:6px">
      <button id="btnAddSeed" style="flex:1">+ 添加节点地址</button>
      <button id="btnSeedAuto" style="flex:1"
        data-tip="立即检查种子心跳：失效的种子会按「加入集群时间」先后顺序由最早加入的节点接替，并同步到全集群">检查替换</button>
    </div>
    <h2>云服务器连接</h2>
    <div class="cloudcard" id="cloudCard">
      <div class="crow">
        <label><input type="checkbox" id="cloudEnabled">经云服务器连接</label>
        <span class="grow"></span>
        <span class="meta" id="cloudMsg">IP 与端口不在页面显示</span>
      </div>
      <div class="cloudproto">
        <div class="cptitle">TCP 隧道 <span class="cstate" id="tcpState">未连接</span>
          <span class="grow"></span><span class="meta" id="tcpCfg">未配置</span></div>
        <div class="crow">
          <label><input type="checkbox" id="tcpProtoEnabled">启用 TCP</label>
          <label><input type="checkbox" id="tcpTls" checked>TLS</label>
        </div>
        <div class="crow">
          <input id="tcpTimeout" type="number" min="1" max="3600" placeholder="建连超时(秒)">
          <input id="tcpHeartbeat" type="number" min="1" max="3600" placeholder="心跳(秒)">
        </div>
        <div class="crow">
          <input id="tcpRetry" type="number" min="0" max="1000" placeholder="重连次数">
          <input id="tcpChannels" type="number" min="1" max="64" placeholder="并发通道">
        </div>
        <div class="crow"><input id="tcpAddress" placeholder="覆写地址（只写入，不回显）"></div>
      </div>
      <div class="cloudproto">
        <div class="cptitle">MQTT 状态通道 <span class="cstate" id="mqttState">未连接</span>
          <span class="grow"></span><span class="meta" id="mqttCfg">未配置</span></div>
        <div class="crow">
          <label><input type="checkbox" id="mqttProtoEnabled">启用 MQTT</label>
          <label><input type="checkbox" id="mqttTls">TLS</label>
        </div>
        <div class="crow">
          <input id="mqttKeepAlive" type="number" min="5" max="3600" placeholder="保活(秒)">
          <input id="mqttQos" type="number" min="0" max="1" placeholder="QoS 0/1">
        </div>
        <div class="crow">
          <input id="mqttConnectTimeout" type="number" min="1" max="300" placeholder="建连超时(秒)">
          <input id="mqttStatusInterval" type="number" min="5" max="3600" placeholder="状态间隔(秒)">
        </div>
        <div class="crow"><input id="mqttClientId" placeholder="客户端 ID（可空）"></div>
        <div class="crow"><input id="mqttTopicPrefix" placeholder="主题前缀"></div>
        <div class="crow"><input id="mqttAddress" placeholder="覆写地址（只写入，不回显）"></div>
      </div>
      <div class="crow">
        <button class="primary" id="btnCloudSave">保存并应用</button>
        <button id="btnCloudConnect">连接</button>
        <button id="btnCloudDisconnect">断开</button>
      </div>
    </div>
    <h2>文件分发</h2>
    <div class="cloudcard" id="distCard">
      <div class="crow">
        <span class="meta">MQTT 通道 · 向集群内所有在线节点分发</span>
        <span class="grow"></span>
        <span class="meta" id="distMsg">空闲</span>
      </div>
      <div class="crow" id="distInfo">发起：未启动 ｜ 接收：空闲</div>
      <div class="crow"><input id="distPaths" placeholder="相对路径（多个用逗号分隔，如 docs/a.txt,b.bin）" style="flex:1"></div>
      <div class="crow">
        <button class="primary" id="btnDistStart">向集群分发</button>
        <button id="btnDistCancel" class="danger">取消任务</button>
      </div>
    </div>
  </div>
  <div class="col main">
    <div class="toolbar">
      <select id="rootSel" title="切换根目录" style="width:auto;max-width:260px"></select>
      <button id="btnAddRoot" title="添加根目录">+ 根目录</button>
      <button id="btnRemoveRoot" class="danger" title="移除当前根目录">−</button>
      <button class="primary" id="btnUpload">上传文件</button>
      <input type="file" id="fileInput" multiple style="display:none">
      <button id="btnMkdir">新建文件夹</button>
      <button id="btnUp">返回上级</button>
      <label class="meta" style="display:flex;gap:5px;align-items:center"><input type="checkbox" id="autoRefresh" checked>自动刷新</label>
    </div>
    <div class="crumb" id="crumb">/</div>
    <div class="filelist">
      <table>
        <thead><tr><th style="width:48%">名称</th><th style="width:14%">大小</th><th style="width:20%">修改时间</th><th style="text-align:right">操作</th></tr></thead>
        <tbody id="files"></tbody>
      </table>
      <div class="preview" id="preview" style="display:none"></div>
    </div>
    <div id="pending"></div>
    <div id="uploads"></div>
  </div>
</div>
<section class="logdock" id="logDock">
  <div class="loghead">
    <button id="btnLogToggle" title="展开/收起日志">▾ 运行日志</button>
    <select id="logLevel" title="日志级别筛选" style="width:auto">
      <option value="all">全部级别</option>
      <option value="info">INFO 及以上</option>
      <option value="warn">WARN 及以上</option>
      <option value="error">仅 ERROR</option>
    </select>
    <input type="text" id="logSearch" placeholder="搜索关键词…" style="width:180px">
    <label class="meta" style="display:flex;gap:5px;align-items:center"><input type="checkbox" id="logAuto" checked>自动滚动</label>
    <span class="meta" id="logStat">0 条</span>
    <span class="grow"></span>
    <button id="btnLogClear" title="清空当前视图">清空</button>
  </div>
  <div class="logbody" id="logList"></div>
</section>
<aside class="drawer" id="taskDrawer">
  <div class="drawerhead">
    <strong>传输任务</strong>
    <span class="meta" id="drawerStat"></span>
    <span class="grow"></span>
    <button id="btnDrawerClose" title="关闭">×</button>
  </div>
  <div class="drawerbody" id="transfers"><div class="meta">暂无任务</div></div>
</aside>
<div class="toasts" id="toasts"></div>

<div class="overlay" id="overlay">
  <div class="dialog">
    <h3 id="dlgTitle">发起传输</h3>
    <div class="field">
      <label>目标终端</label>
      <select id="dlgPeer"></select>
    </div>
    <div class="field">
      <label>动作</label>
      <select id="dlgAction">
        <option value="push">推送文件到对方</option>
        <option value="pushDir">推送目录到对方</option>
        <option value="pull">从对方拉取文件</option>
        <option value="pullDir">从对方拉取目录</option>
        <option value="sync">同步目录到对方</option>
      </select>
    </div>
    <div class="field">
      <label>本地路径（相对当前根目录）</label>
      <input type="text" id="dlgLocal" placeholder="例如 photos/a.jpg">
      <div class="hint" id="dlgLocalHint"></div>
    </div>
    <div class="field">
      <label>对端路径（相对对方存储根目录）</label>
      <input type="text" id="dlgRemote" placeholder="例如 backup/a.jpg">
      <div class="hint">推送留空则使用原文件名；拉取/同步必须填写。</div>
    </div>
    <div class="field" id="dlgDeleteWrap" style="display:none">
      <label><input type="checkbox" id="dlgDelete"> 镜像删除对方多余文件（仅同步）</label>
    </div>
    <div class="err" id="dlgErr"></div>
    <div class="foot">
      <button id="dlgCancel">取消</button>
      <button class="primary" id="dlgSubmit">开始</button>
    </div>
  </div>
</div>

<script>
var S={state:null,node:null,root:-1,cwd:'',entries:[],peers:[],seeds:[],transfers:[],preview:null,auto:true,busy:false,pending:[],tree:{},picked:{},pullJobs:{},anchor:null,logs:[],logSeq:null,logUnread:0};
var $=function(id){return document.getElementById(id);};
function esc(s){return String(s).replace(/[&<>"']/g,function(c){return {'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c];});}
function fmt(n){n=Number(n)||0;if(n<1024)return n+' B';if(n<1048576)return (n/1024).toFixed(1)+' KB';if(n<1073741824)return (n/1048576).toFixed(1)+' MB';return (n/1073741824).toFixed(2)+' GB';}
function join(a,b){if(!a||a==='.')return b;if(!b)return a;return a.replace(/\/+$/,'')+'/'+b.replace(/^\/+/,'');}
function parent(p){if(!p||p==='.')return '';var i=p.lastIndexOf('/');return i<0?'':p.slice(0,i);}
function mtime(sec){if(!sec)return '-';var d=new Date(sec*1000);return d.toLocaleString();}
function api(path,opt){opt=opt||{};return fetch(path,opt).then(function(r){return r.json().then(function(j){if(!r.ok||j.ok===false)throw new Error(j.error||('HTTP '+r.status));return j;});});}
function post(path,body){return api(path,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body||{})});}
function q(root,path){return 'root='+encodeURIComponent(root)+'&path='+encodeURIComponent(path||'');}

function loadState(){
  return api('/api/state').then(function(d){
    S.state=d;S.peers=d.peers||[];S.seeds=d.seeds||[];
    if(S.root<0)S.root=d.activeRoot||0;
    $('selfSn').title='SN '+(d.node.sn||'-')+'\n节点 ID '+(d.node.id||'')
      +'\n协议端口 '+d.ports.proto+' · 网页端口 '+d.ports.http;
    updateSelfCard(d.node);
    renderRoots();renderSeeds();renderPeers();
  }).catch(function(){});
}
/* 开机自启：勾选即注册/卸载系统服务（等价 --install-autostart / --uninstall-autostart） */
function loadAutostart(){
  return api('/api/autostart').then(function(d){
    var wrap=$('autostartWrap'),box=$('autostart'),stat=$('autostartStat');
    if(!d.supported){wrap.style.display='none';return;}
    wrap.style.display='flex';
    if(!S.autostartBusy){box.checked=!!d.installed;box.disabled=false;}
    stat.textContent=d.installed?(d.running?'运行中':'未运行'):'';
    stat.className='namestat'+(d.installed&&!d.running?' bad':'');
    wrap.title=(d.serviceName||'')+(d.detail?('\n'+d.detail):'');
  }).catch(function(){});
}
function setAutostart(on){
  var box=$('autostart'),stat=$('autostartStat');
  S.autostartBusy=true;box.disabled=true;
  stat.textContent='处理中…';stat.className='namestat';
  post('/api/autostart',{enabled:on}).then(function(){
    stat.textContent='已生效';
    return loadAutostart();
  }).catch(function(e){
    box.checked=!on;stat.textContent=e.message||'操作失败';stat.className='namestat bad';
    // 卸载会停掉当前进程本身，响应可能收不到：稍后按真实状态回填
    setTimeout(loadAutostart,1500);
  }).then(function(){S.autostartBusy=false;box.disabled=false;});
}
$('autostart').onchange=function(){setAutostart(this.checked);};

/* 本机节点卡片：SN 只读（唯一身份），名称可编辑并实时保存 */
function updateSelfCard(node){
  if(!node)return;
  S.node=node;
  $('selfSn').textContent=node.sn||'—';
  var input=$('selfName');
  if(document.activeElement!==input)input.value=node.name||'';
  input.title='名称保存后立即生效；非法字符会被过滤';
}
var nameTimer=null;
function nameStatus(text,bad){
  var el=$('nameStat');
  el.textContent=text||'';
  el.className='namestat'+(bad?' bad':'');
}
function saveNodeName(){
  var input=$('selfName');
  var raw=input.value;
  // 与服务端一致：过滤控制字符与 \ / : * ? " < > |
  var cleaned=raw.replace(/[\x00-\x1F\x7F\\/:*?"<>|]/g,'').replace(/\s+/g,' ').trim().slice(0,32);
  if(cleaned!==raw)input.value=cleaned;
  if(!cleaned){nameStatus('名称不能为空',true);return;}
  if(S.node&&cleaned===S.node.name){nameStatus('已保存');return;}
  nameStatus('保存中…');
  post('/api/node/name',{name:cleaned}).then(function(r){
    nameStatus('已保存');
    if(S.node)S.node.name=r.name;
    input.value=r.name;
    loadState();
  }).catch(function(e){
    nameStatus(e.message,true);
  });
}
$('selfName').oninput=function(){
  if(nameTimer)clearTimeout(nameTimer);
  nameStatus('');
  nameTimer=setTimeout(saveNodeName,600);
};
$('selfName').onblur=function(){
  if(nameTimer){clearTimeout(nameTimer);nameTimer=null;saveNodeName();}
};
$('selfName').onkeydown=function(ev){
  if(ev.key==='Enter'){ev.preventDefault();this.blur();}
};
$('btnCopySn').onclick=function(){
  var sn=$('selfSn').textContent;
  if(!sn||sn==='—')return;
  var done=function(){nameStatus('SN 已复制');};
  if(navigator.clipboard&&navigator.clipboard.writeText)navigator.clipboard.writeText(sn).then(done,function(){prompt('复制 SN',sn);});
  else prompt('复制 SN',sn);
};
function renderRoots(){
  var sel=$('rootSel');sel.innerHTML='';
  (S.state.roots||[]).forEach(function(r){
    var o=document.createElement('option');o.value=r.index;
    o.textContent=(r.index+1)+'. '+(r.label?r.label+' · ':'')+r.path+(r.exists?'':'（缺失）');
    sel.appendChild(o);
  });
  if(S.root>=0)sel.value=S.root;
}
function switchRoot(i){
  post('/api/roots/active',{index:i}).then(function(){S.root=i;S.cwd='';loadState();openDir('');}).catch(function(e){alert(e.message);});
}
$('rootSel').onchange=function(){switchRoot(Number(this.value));};
function openDir(path){
  S.cwd=path;S.preview=null;$('preview').style.display='none';
  $('crumb').textContent='/'+path;
  var roots=(S.state&&S.state.roots)||[];
  var cur=null;
  for(var i=0;i<roots.length;i++){if(roots[i].index===S.root){cur=roots[i];break;}}
  $('rootSel').title=cur?('当前根目录 '+(cur.index+1)+'：'+cur.path):'切换根目录';
  api('/api/tree?'+q(S.root,path)).then(function(d){
    S.entries=d.entries||[];renderFiles();
  }).catch(function(e){$('files').innerHTML='<tr><td colspan="4" class="empty">加载失败：'+esc(e.message)+'</td></tr>';});
}
function renderFiles(){
  var tb=$('files');tb.innerHTML='';
  if(!S.entries.length){tb.innerHTML='<tr><td colspan="4" class="empty">（空目录）</td></tr>';return;}
  S.entries.forEach(function(e){
    var tr=document.createElement('tr');
    var name=document.createElement('td');name.className='name';
    var a=document.createElement('a');a.textContent=(e.dir?'📁 ':'📄 ')+e.name;a.href='#';
    if(e.dir)a.className='dir';
    a.onclick=function(ev){ev.preventDefault();if(e.dir)openDir(join(S.cwd,e.name));else previewFile(e.name);};
    name.appendChild(a);
    var size=document.createElement('td');size.className='size';size.textContent=e.dir?'-':fmt(e.size);
    var mt=document.createElement('td');mt.className='size';mt.textContent=mtime(e.mtime);
    var ops=document.createElement('td');ops.className='ops';
    if(!e.dir){
      ops.appendChild(mkBtn('下载',function(){location.href='/download?'+q(S.root,join(S.cwd,e.name));}));
      ops.appendChild(mkBtn('推送',function(){openTransferDialog('push',join(S.cwd,e.name));}));
    }else{
      ops.appendChild(mkBtn('推送',function(){openTransferDialog('pushDir',join(S.cwd,e.name));}));
    }
    ops.appendChild(mkBtn('重命名',function(){renameEntry(e.name);}));
    ops.appendChild(mkBtn('删除',function(){deleteEntry(e.name,e.dir);}));
    tr.appendChild(name);tr.appendChild(size);tr.appendChild(mt);tr.appendChild(ops);
    tb.appendChild(tr);
  });
}
function mkBtn(text,fn){var b=document.createElement('button');b.textContent=text;b.onclick=fn;return b;}
function previewFile(name){
  var path=join(S.cwd,name);
  api('/api/preview?'+q(S.root,path)).then(function(d){
    var box=$('preview');box.style.display='block';
    if(d.kind==='text'){
      box.innerHTML='<h3>'+esc(path)+' · '+fmt(d.size)+(d.truncated?'（已截断）':'')+'</h3><pre></pre>';
      box.querySelector('pre').textContent=d.text;
    }else if(d.kind==='image'){
      box.innerHTML='<h3>'+esc(path)+' · '+fmt(d.size)+'</h3><img alt="preview">';
      box.querySelector('img').src='/raw?'+q(S.root,path);
    }else{
      box.innerHTML='<h3>'+esc(path)+'</h3><div class="meta">该类型暂不支持在线预览，可下载后查看。</div>';
    }
  }).catch(function(e){alert(e.message);});
}
function renameEntry(name){
  var next=prompt('新名称',name);if(!next||next===name)return;
  post('/api/fs/rename',{root:S.root,from:join(S.cwd,name),to:join(S.cwd,next)}).then(refreshNow).catch(function(e){alert(e.message);});
}
function deleteEntry(name,isDir){
  var tip=isDir?'递归删除目录「'+name+'」？该操作不可恢复。':'删除文件「'+name+'」？';
  if(!confirm(tip))return;
  post('/api/fs/delete',{root:S.root,path:join(S.cwd,name),recursive:!!isDir}).then(refreshNow).catch(function(e){alert(e.message);});
}
function refreshNow(){openDir(S.cwd);}

/* ---------- 终端节点树：文件勾选 / 分页 / 拉取 ---------- */
var PEER_PAGE=100;                                  // 每个节点每页显示条目数
var PICKED_KEY='fileserver.picked.v1:'+location.port;
function keyOf(peerId,rel){return peerId+'|'+rel;}
function savePicked(){try{sessionStorage.setItem(PICKED_KEY,JSON.stringify(S.picked||{}));}catch(e){}}
function loadPicked(){try{S.picked=JSON.parse(sessionStorage.getItem(PICKED_KEY)||'{}')||{};}catch(e){S.picked={};}}
function peerNodeState(id){
  if(!S.tree[id])S.tree[id]={open:false,path:'',entries:[],loading:false,page:0};
  if(typeof S.tree[id].page!=='number')S.tree[id].page=0;
  return S.tree[id];
}
function filesOf(list){return list.filter(function(e){return !e.dir;});}
/* 以 SN 作为节点在界面状态里的核心索引；老节点没有 SN 时退回用 ID */
function nodeKey(p){return (p&&p.sn)||(p&&p.id)||'';}
function pageWindow(st){
  var start=(st.page||0)*PEER_PAGE;
  return {start:start,items:st.entries.slice(start,start+PEER_PAGE)};
}
function pickedCount(){return Object.keys(S.picked||{}).length;}
function isPicked(owner,rel){return !!S.picked[keyOf(owner,rel)];}
function setPicked(owner,peerId,rel,on){
  var k=keyOf(owner,rel);
  if(on)S.picked[k]={peerId:peerId,owner:owner,path:rel};
  else{delete S.picked[k];delete S.pullJobs[k];}
  savePicked();
}
/* 单个文件的拉取状态（取自传输任务表） */
function jobInfo(key){
  var job=(S.pullJobs||{})[key];
  if(!job)return null;
  if(job.error)return {state:'failed',text:'失败：'+job.error,pct:0};
  var t=(S.transfers||[]).filter(function(x){return x.id===job.id;})[0];
  if(!t)return {state:'queued',text:'已提交',pct:0};
  var pct=t.total>0?Math.min(100,t.done*100/t.total):(t.state==='done'?100:0);
  if(t.state==='done')return {state:'done',text:'完成',pct:100};
  if(t.state==='failed')return {state:'failed',text:'失败'+(t.message?'：'+t.message:''),pct:pct};
  if(t.state==='queued')return {state:'queued',text:'排队中',pct:0};
  return {state:'running',text:'拉取 '+pct.toFixed(0)+'%',pct:pct};
}
function updatePickInfo(){
  var n=pickedCount();
  var running=0,done=0,failed=0;
  Object.keys(S.pullJobs||{}).forEach(function(k){
    var s=(jobInfo(k)||{}).state;
    if(s==='done')done++;else if(s==='failed')failed++;else running++;
  });
  var parts=[];
  if(n)parts.push('已选 '+n+' 个文件');
  if(running)parts.push('进行中 '+running);
  if(done)parts.push('完成 '+done);
  if(failed)parts.push('失败 '+failed);
  $('pickInfo').textContent=parts.length?parts.join(' · '):'';
  $('btnPullSel').disabled=!n;
  $('btnClearSel').disabled=!n;
}
/* 不重建 DOM 地同步勾选态、全选态、计数与每行状态 */
function syncPeerUI(){
  document.querySelectorAll('.pfrow[data-key]').forEach(function(row){
    var key=row.getAttribute('data-key');
    var on=!!S.picked[key];
    row.classList.toggle('sel',on);
    var c=row.querySelector('input[type=checkbox]');
    if(c&&c.checked!==on)c.checked=on;
    var stt=row.querySelector('[data-status]');
    if(stt){
      var info=jobInfo(key);
      stt.textContent=info?info.text:'';
      stt.className='pstatus'+(info?' '+info.state:'');
    }
  });
  document.querySelectorAll('.pbody[data-peer]').forEach(function(body){
    var id=body.getAttribute('data-peer'),st=S.tree[id];
    if(!st)return;
    var pg=pageWindow(st);
    var pageFiles=filesOf(pg.items);
    var all=filesOf(st.entries);
    var pageSel=pageFiles.filter(function(e){return isPicked(id,join(st.path,e.name));}).length;
    var allSel=all.filter(function(e){return isPicked(id,join(st.path,e.name));}).length;
    var box=body.querySelector('.phead input[type=checkbox]');
    if(box){box.checked=pageFiles.length>0&&pageSel===pageFiles.length;
      box.indeterminate=pageSel>0&&pageSel<pageFiles.length;}
    var cnt=body.querySelector('.pcount');
    if(cnt)cnt.textContent='本页 '+pageFiles.length+' 个文件 · 已选 '+allSel+(st.entries.length>PEER_PAGE?(' / 共 '+st.entries.length+' 项'):'');
    var pb=body.querySelector('[data-pullall]');
    if(pb)pb.disabled=!allSel;
  });
  document.querySelectorAll('.pnode[data-peer]').forEach(function(box){
    var id=box.getAttribute('data-peer'),st=S.tree[id];
    if(!st)return;
    var all=filesOf(st.entries);
    var sel=all.filter(function(e){return isPicked(id,join(st.path,e.name));}).length;
    var chk=box.querySelector('.prow input[type=checkbox]');
    if(chk){chk.checked=all.length>0&&sel===all.length;chk.indeterminate=sel>0&&sel<all.length;}
  });
  updatePickInfo();
}
/* 行点击：普通=单选，Ctrl/Cmd=切换，Shift=区间选择 */
function selectRange(p,st,idx,ev){
  var owner=nodeKey(p);
  var e=st.entries[idx];
  if(!e||e.dir)return;
  var rel=join(st.path,e.name);
  var anchor=(S.anchor&&S.anchor.id===owner&&S.anchor.path===st.path)?S.anchor:null;
  if(ev.shiftKey&&anchor){
    var from=-1;
    st.entries.forEach(function(it,i){if(join(st.path,it.name)===anchor.rel)from=i;});
    if(from>=0){
      var lo=Math.min(from,idx),hi=Math.max(from,idx);
      for(var i=lo;i<=hi;i++){
        var it=st.entries[i];
        if(!it.dir)setPicked(owner,p.id,join(st.path,it.name),true);
      }
      syncPeerUI();
      return;
    }
  }
  if(ev.ctrlKey||ev.metaKey){
    setPicked(owner,p.id,rel,!isPicked(owner,rel));
    S.anchor={id:owner,path:st.path,rel:rel};
    syncPeerUI();
    return;
  }
  st.entries.forEach(function(it){if(!it.dir)setPicked(owner,p.id,join(st.path,it.name),false);});
  setPicked(owner,p.id,rel,true);
  S.anchor={id:owner,path:st.path,rel:rel};
  syncPeerUI();
}
function clearSelection(){
  S.picked={};S.pullJobs={};S.anchor=null;
  savePicked();renderPeers();
}
function loadPeerDir(p,path){
  var st=peerNodeState(nodeKey(p));
  st.path=path||'';st.page=0;st.loading=true;st.open=true;renderPeers();
  api('/api/peer/tree?peerId='+encodeURIComponent(p.id)+'&path='+encodeURIComponent(st.path))
    .then(function(d){st.entries=d.entries||[];st.loading=false;renderPeers();})
    .catch(function(e){st.loading=false;st.entries=[];renderPeers();alert('读取 '+p.name+' 失败：'+e.message);});
}
function renderPeers(){
  var el=$('peers');el.innerHTML='';
  var online=S.peers.filter(function(p){return p.online;}).length;
  $('peerCount').textContent='('+online+' 在线 / '+S.peers.length+' 已知)';
  if(!S.peers.length){
    el.innerHTML='<div class="meta" title="同一网段会广播自动发现；跨网段请在下方添加种子节点地址">暂无在线终端</div>';
    updatePickInfo();return;
  }
  S.peers.forEach(function(p){
    var nk=nodeKey(p);
    var st=peerNodeState(nk);
    var box=document.createElement('div');box.className='pnode'+(p.online?'':' off');
    box.setAttribute('data-peer',nk);

    var row=document.createElement('div');row.className='prow';
    var chk=document.createElement('input');chk.type='checkbox';
    chk.title='全选该节点当前目录的全部文件（跨页）';
    chk.disabled=!p.online;
    chk.onchange=function(){
      var on=chk.checked;
      filesOf(st.entries).forEach(function(e){setPicked(nk,p.id,join(st.path,e.name),on);});
      syncPeerUI();
    };
    row.appendChild(chk);

    var tw=document.createElement('span');tw.className='twisty';tw.textContent=st.open?'▾':'▸';
    row.appendChild(tw);

    var nm=document.createElement('span');nm.className='pname';nm.textContent=p.name||p.id.slice(0,8);
    nm.title=p.sn?('SN '+p.sn):'老版本节点（无 SN）';
    row.appendChild(nm);

    var dot=document.createElement('span');dot.className='dot'+(p.online?' on':'');row.appendChild(dot);

    var toggle=function(){st.open=!st.open;if(st.open&&!st.entries.length)loadPeerDir(p,st.path);else renderPeers();};
    tw.onclick=toggle;nm.onclick=toggle;
    box.appendChild(row);

    // SN 作为节点的核心索引单独一行展示，附 IP 与网页端口
    var meta=document.createElement('div');meta.className='pmeta';
    meta.textContent=(p.sn?'SN '+p.sn+' · ':'')+p.ip+':'+p.httpPort+(p.seed?' · 种子':'');
    box.appendChild(meta);

    if(st.open){
      var body=document.createElement('div');body.className='pbody';
      body.setAttribute('data-peer',nk);

      var crumb=document.createElement('div');crumb.className='pcrumbs';
      if(st.path)crumb.appendChild(mkBtn('↑ 上级',function(){loadPeerDir(p,parent(st.path));}));
      var cur=document.createElement('span');cur.className='meta';cur.textContent='/'+st.path;
      crumb.appendChild(cur);
      crumb.appendChild(mkBtn('刷新',function(){loadPeerDir(p,st.path);}));
      body.appendChild(crumb);

      if(st.loading){
        body.insertAdjacentHTML('beforeend','<div class="meta">读取中…</div>');
      }else if(!st.entries.length){
        body.insertAdjacentHTML('beforeend','<div class="meta">（空目录）</div>');
      }else{
        var pg=pageWindow(st);
        var pageFiles=filesOf(pg.items);
        var allSel=filesOf(st.entries).filter(function(e){return isPicked(nk,join(st.path,e.name));}).length;

        var head=document.createElement('div');head.className='phead';
        var all=document.createElement('input');all.type='checkbox';
        all.title='全选/取消全选本页文件';
        var pageSel=pageFiles.filter(function(e){return isPicked(nk,join(st.path,e.name));}).length;
        all.checked=pageFiles.length>0&&pageSel===pageFiles.length;
        all.indeterminate=pageSel>0&&pageSel<pageFiles.length;
        all.onchange=function(){
          var on=all.checked;
          pageFiles.forEach(function(e){setPicked(nk,p.id,join(st.path,e.name),on);});
          syncPeerUI();
        };
        head.appendChild(all);

        var cnt=document.createElement('span');cnt.className='meta pcount';
        cnt.textContent='本页 '+pageFiles.length+' 个文件 · 已选 '+allSel
          +(st.entries.length>PEER_PAGE?(' / 共 '+st.entries.length+' 项'):'');
        head.appendChild(cnt);

        var pbtn=mkBtn('拉取已选',function(){pullSelected();});
        pbtn.setAttribute('data-pullall','1');
        pbtn.disabled=!allSel;
        head.appendChild(pbtn);

        if(st.entries.length>PEER_PAGE){
          var pages=Math.ceil(st.entries.length/PEER_PAGE);
          var prev=mkBtn('‹ 上一页',function(){if(st.page>0){st.page--;renderPeers();}});
          prev.disabled=st.page<=0;head.appendChild(prev);
          var info=document.createElement('span');info.className='meta';
          info.textContent=(st.page+1)+' / '+pages;
          head.appendChild(info);
          var next=mkBtn('下一页 ›',function(){if(st.page+1<pages){st.page++;renderPeers();}});
          next.disabled=st.page+1>=pages;head.appendChild(next);
        }
        body.appendChild(head);

        var list=document.createElement('div');
        pg.items.forEach(function(e,offset){
          var idx=pg.start+offset;
          var rel=join(st.path,e.name);
          var key=keyOf(nk,rel);
          var f=document.createElement('div');f.className='pfrow';
          f.setAttribute('data-key',key);
          if(!e.dir&&S.picked[key])f.classList.add('sel');

          if(e.dir){
            var sp=document.createElement('span');sp.className='spacer';f.appendChild(sp);
          }else{
            var c=document.createElement('input');c.type='checkbox';c.checked=!!S.picked[key];
            c.onclick=function(ev){ev.stopPropagation();};
            c.onchange=function(){
              setPicked(nk,p.id,rel,c.checked);
              if(c.checked)S.anchor={id:nk,path:st.path,rel:rel};
              syncPeerUI();
            };
            f.appendChild(c);
          }

          var n2=document.createElement('span');n2.className='nm'+(e.dir?' dir':'');
          n2.textContent=(e.dir?'📁 ':'📄 ')+e.name;
          if(e.dir)n2.onclick=function(ev){ev.stopPropagation();loadPeerDir(p,rel);};
          f.appendChild(n2);

          var sz=document.createElement('span');sz.className='size';sz.textContent=e.dir?'':fmt(e.size);
          f.appendChild(sz);

          if(!e.dir){
            var stt=document.createElement('span');stt.className='pstatus';
            stt.setAttribute('data-status',key);
            var info0=jobInfo(key);
            if(info0){stt.textContent=info0.text;stt.className='pstatus '+info0.state;}
            f.appendChild(stt);
          }

          f.appendChild(mkBtn(e.dir?'拉取目录':'拉取',function(){pullFromPeer(p,rel,e.dir,key);}));
          if(!e.dir){
            f.onclick=function(ev){
              if(ev.target.tagName==='BUTTON'||ev.target.tagName==='INPUT')return;
              selectRange(p,st,idx,ev);
            };
          }
          list.appendChild(f);
        });
        body.appendChild(list);
      }
      box.appendChild(body);
    }
    el.appendChild(box);
  });
  syncPeerUI();
}
/* 把对端某个文件/目录拉取到本地当前目录 */
function pullFromPeer(p,rel,isDir,key){
  var name=rel.split('/').pop();
  var body={action:isDir?'pullDir':'pull',peerId:p.id,root:S.root,path:join(S.cwd,name),remotePath:rel};
  return post('/api/transfer',body).then(function(r){
    if(key)S.pullJobs[key]={id:r.id};
    pollTransfers();
  }).catch(function(e){
    if(key)S.pullJobs[key]={id:-1,error:e.message};
    syncPeerUI();
    alert('发起拉取失败：'+e.message);
  });
}
function pullSelected(){
  var keys=Object.keys(S.picked||{});
  if(!keys.length)return;
  var chain=Promise.resolve(),failed=0;
  keys.forEach(function(key){
    var it=S.picked[key];
    var peer=S.peers.filter(function(x){return x.id===it.peerId;})[0];
    var name=it.path.split('/').pop();
    chain=chain.then(function(){
      if(!peer){failed++;S.pullJobs[key]={id:-1,error:'终端已离线'};return;}
      return post('/api/transfer',{action:'pull',peerId:peer.id,root:S.root,
        path:join(S.cwd,name),remotePath:it.path})
        .then(function(r){S.pullJobs[key]={id:r.id};})
        .catch(function(e){failed++;S.pullJobs[key]={id:-1,error:e.message};});
    });
  });
  chain.then(function(){
    pollTransfers();syncPeerUI();refreshNow();
    if(failed)alert('有 '+failed+' 个文件未能发起拉取');
  });
}
function renderSeeds(){
  var el=$('seeds');el.innerHTML='';
  if(!S.seeds.length){el.innerHTML='<div class="meta" title="广播无法穿过路由器；跨网段时填写对方 IP 或 IP:发现端口，对方会通过单播心跳被发现">未配置</div>';return;}
  S.seeds.forEach(function(s){
    var addr=typeof s==='string'?s:(s.address||'');
    var d=document.createElement('div');d.className='seed';
    var info;
    if(typeof s==='string')info='地址';
    else if(!s.known)info='等待心跳';
    else info='加入 '+fmtTs(s.joinedAt)+(s.online===false?' · 离线':'')+(s.name?' · '+s.name:'');
    d.innerHTML='<span>'+esc(addr)+'<div class="sinfo">'+esc(info)+'</div></span>';
    var b=mkBtn('移除',function(){post('/api/peers/remove',{host:addr}).then(function(r){S.seeds=r.seeds||[];renderSeeds();loadState();}).catch(function(e){alert(e.message);});});
    d.appendChild(b);el.appendChild(d);
  });
}
/** 时间戳（毫秒）格式化；0 表示未知 */
function fmtTs(ms){if(!ms)return '未知';var d=new Date(Number(ms));return d.toLocaleString();}
/** 一次性浮动提示（种子替换结果等轻量反馈） */
function flash(text,bad){
  var el=document.createElement('div');el.className='toast'+(bad?' bad':' ok');
  el.innerHTML='<div class="tt"><b></b><span>种子节点</span></div>';
  el.querySelector('b').textContent=text;
  $('toasts').appendChild(el);
  setTimeout(function(){if(el.parentNode)el.parentNode.removeChild(el);},4500);
}
/* ---------- 云服务器连接（TCP 隧道 + MQTT 状态通道） ---------- */
function cloudNum(id){var v=$(id).value.trim();return v===''?undefined:Number(v);}
function renderCloud(d){
  var cfg=d.config||{},st=d.status||{},tcpCfg=cfg.tcp||{},mqCfg=cfg.mqtt||{};
  var tcpSt=st.tcp||{},mqSt=st.mqtt||{},box=$('cloudCard');
  if(!box.dataset.init){
    $('cloudEnabled').checked=!!cfg.enabled;
    $('tcpProtoEnabled').checked=!!tcpCfg.enabled;
    $('tcpTls').checked=!!tcpCfg.tls;
    if(tcpCfg.connectTimeout)$('tcpTimeout').value=tcpCfg.connectTimeout;
    if(tcpCfg.heartbeat)$('tcpHeartbeat').value=tcpCfg.heartbeat;
    if(tcpCfg.retry!==undefined)$('tcpRetry').value=tcpCfg.retry;
    if(tcpCfg.maxChannels)$('tcpChannels').value=tcpCfg.maxChannels;
    $('mqttProtoEnabled').checked=!!mqCfg.enabled;
    $('mqttTls').checked=!!mqCfg.tls;
    if(mqCfg.keepAlive)$('mqttKeepAlive').value=mqCfg.keepAlive;
    if(mqCfg.qos!==undefined)$('mqttQos').value=mqCfg.qos;
    if(mqCfg.connectTimeout)$('mqttConnectTimeout').value=mqCfg.connectTimeout;
    if(mqCfg.statusInterval)$('mqttStatusInterval').value=mqCfg.statusInterval;
    $('mqttClientId').value=mqCfg.clientId||'';
    $('mqttTopicPrefix').value=mqCfg.topicPrefix||'fsrelay/nodes';
    box.dataset.init='1';
  }
  $('tcpCfg').textContent=tcpCfg.configured?'已配置':'未配置';
  $('mqttCfg').textContent=mqCfg.configured?'已配置':'未配置';
  var tcpOn=!!tcpSt.connected,mqOn=!!mqSt.connected;
  $('tcpState').textContent=tcpOn?'已连接':(tcpSt.state||'未连接');
  $('tcpState').className='cstate'+(tcpOn?' on':'');
  $('mqttState').textContent=mqOn?'已连接':(mqSt.state||'未连接');
  $('mqttState').className='cstate'+(mqOn?' on':'');
  var err=tcpSt.lastError||mqSt.lastError||'';
  if(err)$('cloudMsg').textContent='最近错误：'+err;
}
function loadCloud(){api('/api/cloud').then(renderCloud).catch(function(){});}
function cloudBody(){
  return {enabled:$('cloudEnabled').checked,
    tcp:{enabled:$('tcpProtoEnabled').checked,tls:$('tcpTls').checked,
      connectTimeout:cloudNum('tcpTimeout'),heartbeat:cloudNum('tcpHeartbeat'),
      retry:cloudNum('tcpRetry'),maxChannels:cloudNum('tcpChannels')},
    mqtt:{enabled:$('mqttProtoEnabled').checked,tls:$('mqttTls').checked,
      keepAlive:cloudNum('mqttKeepAlive'),qos:cloudNum('mqttQos'),
      connectTimeout:cloudNum('mqttConnectTimeout'),statusInterval:cloudNum('mqttStatusInterval'),
      clientId:$('mqttClientId').value.trim(),topicPrefix:$('mqttTopicPrefix').value.trim()},
    tcpAddress:$('tcpAddress').value.trim(),mqttAddress:$('mqttAddress').value.trim()};
}
$('btnCloudSave').onclick=function(){
  post('/api/cloud/config',cloudBody()).then(function(r){
    $('tcpAddress').value='';$('mqttAddress').value='';
    $('cloudCard').dataset.init='';renderCloud(r);
    $('cloudMsg').textContent=r.applyError?('已保存，但连接异常：'+r.applyError):'已保存并即时生效';
  }).catch(function(e){$('cloudMsg').textContent='保存失败：'+e.message;});
};
$('btnCloudConnect').onclick=function(){
  post('/api/cloud/action',{action:'connect'}).then(function(r){
    $('cloudCard').dataset.init='';renderCloud(r);$('cloudMsg').textContent='已请求连接';
  }).catch(function(e){$('cloudMsg').textContent='连接失败：'+e.message;});
};
$('btnCloudDisconnect').onclick=function(){
  post('/api/cloud/action',{action:'disconnect'}).then(function(r){
    $('cloudCard').dataset.init='';renderCloud(r);$('cloudMsg').textContent='已断开';
  }).catch(function(e){$('cloudMsg').textContent='断开失败：'+e.message;});
};
// ---- 文件分发（MQTT，第 15 章） ----
function distName(state){var m={idle:'空闲',prepare:'准备中',announce:'通知中',waitJoin:'等待加入',
  streaming:'发送中',settle:'收尾确认',repair:'重传中',collect:'收集确认',done:'已完成',
  partial:'部分完成',failed:'失败',canceled:'已取消'};return m[state]||state;}
function renderDist(d){if(!d)return;var s=d.sender||{},r=d.receiver||{},sp=d.spool||{},parts=[];
  var head=(s.taskId?'任务 '+s.taskId.slice(0,8)+'…':'未启动');
  parts.push(head+' · '+distName(s.state));
  if(s.total)parts.push('已发 '+s.sent+'/'+s.total);
  if(s.ready||s.skipped)parts.push('ready '+s.ready+' 跳过 '+s.skipped);
  if(s.retryRounds)parts.push('重传 '+s.retryRounds+' 轮');
  var acks=(s.acks||[]).length; if(acks)parts.push('确认 '+acks);
  var recv=r.active?('接收 '+(r.taskId||'').slice(0,8)+'… '+(r.received||0)+'/'+(r.total||0)
      +(r.duplicates?(' 重复'+r.duplicates):'')):(r.committed&&r.committed.length?'已提交 '+r.committed.length+' 个文件':'空闲');
  var spoolInfo=(sp.total?(' ｜ 暂存 '+sp.done+'/'+sp.total+(sp.failed?(' 失败 '+sp.failed):'')+' 在线 '+sp.onlineNodes):'');
  $('distInfo').textContent='发起：'+parts.join(' ｜ ')+'　接收：'+recv+spoolInfo;
  if(d.activeRoute==='spool')$('distMsg').textContent='大文件走云端暂存…';
  else if(s.state==='done')$('distMsg').textContent='全部节点接收完成';
  else if(s.state==='partial')$('distMsg').textContent='部分节点未完成，可重推';
  else if(s.state==='canceled')$('distMsg').textContent='任务已取消';
  else if(s.state==='failed')$('distMsg').textContent='任务失败';
  else if(s.state==='streaming'||s.state==='settle'||s.state==='repair')$('distMsg').textContent='分发进行中…';
}
function loadDist(){api('/api/dist').then(function(x){renderDist(x.dist);}).catch(function(){});}
$('btnDistStart').onclick=function(){
  var v=$('distPaths').value.trim();
  if(!v){$('distMsg').textContent='请输入要分发的文件相对路径';return;}
  var paths=v.split(',').map(function(x){return x.trim();}).filter(Boolean);
  post('/api/dist/start',{paths:paths}).then(function(r){
    $('distMsg').textContent=r.ok?('任务已启动：'+r.taskId.slice(0,8)+'…'):('启动失败：'+(r.error||''));
    loadDist();
  }).catch(function(e){$('distMsg').textContent='请求失败：'+e.message;});
};
$('btnDistCancel').onclick=function(){
  post('/api/dist/cancel',{}).then(function(r){
    $('distMsg').textContent=r.ok?'已请求取消':('取消失败：'+(r.error||''));
    loadDist();
  }).catch(function(e){$('distMsg').textContent='请求失败：'+e.message;});
};
function openTransferDialog(action,localPath,peerId){  $('dlgTitle').textContent='发起传输';
  $('dlgErr').textContent='';
  $('dlgAction').value=action||'push';
  $('dlgLocal').value=localPath||'';
  $('dlgRemote').value='';
  $('dlgLocalHint').textContent='相对当前根目录「'+((S.state.roots||[])[S.root]||{}).path+'」，留空表示根目录本身';
  var sel=$('dlgPeer');sel.innerHTML='';
  S.peers.forEach(function(p){var o=document.createElement('option');o.value=p.id;o.textContent=(p.online?'● ':'○ ')+(p.name||p.id.slice(0,8))+' ('+p.ip+')';sel.appendChild(o);});
  if(peerId)sel.value=peerId;
  if(!S.peers.length){$('dlgErr').textContent='还没有发现其他终端';}
  syncDialog();
  $('overlay').classList.add('show');
}
function syncDialog(){
  var a=$('dlgAction').value;
  $('dlgDeleteWrap').style.display=a==='sync'?'block':'none';
  $('dlgRemote').disabled=false;
}
$('dlgAction').onchange=syncDialog;
$('dlgCancel').onclick=function(){$('overlay').classList.remove('show');};
$('overlay').onclick=function(ev){if(ev.target===$('overlay'))$('overlay').classList.remove('show');};
$('dlgSubmit').onclick=function(){
  var action=$('dlgAction').value;
  var body={action:action,peerId:$('dlgPeer').value,root:S.root,path:$('dlgLocal').value,remotePath:$('dlgRemote').value,deleteExtras:$('dlgDelete').checked};
  post('/api/transfer',body).then(function(){ $('overlay').classList.remove('show');pollTransfers(); }).catch(function(e){$('dlgErr').textContent=e.message;});
};

function pollTransfers(){
  api('/api/transfers').then(function(d){
    S.transfers=d.transfers||[];
    renderTransfers();
    syncPeerUI();
    syncToasts();
    updateTaskBadge();
  }).catch(function(){});
}
var lastT={};
function renderTransfers(){
  var el=$('transfers');el.innerHTML='';
  if(!S.transfers.length){el.innerHTML='<div class="meta">暂无任务</div>';return;}
  S.transfers.slice(0,12).forEach(function(t){
    var pct=t.total>0?Math.min(100,t.done*100/t.total):(t.state==='done'?100:0);
    var cls=t.state==='done'?'ok':(t.state==='failed'?'bad':'');
    var label=t.actionText||t.action;
    var now=Date.now(),speed='';
    if(t.state==='running'){
      var prev=lastT[t.id];
      if(prev&&now>prev.at){var bps=(t.done-prev.done)/((now-prev.at)/1000);if(bps>0)speed=' · '+fmt(bps)+'/s';}
      lastT[t.id]={at:now,done:t.done};
    }
    var d=document.createElement('div');d.className='transfer';
    d.innerHTML='<div class="top"><span class="t">'+esc(label)+' → '+esc(t.peerName||t.host)+'</span><span class="st '+cls+'">'+esc(t.state)+'</span></div>'
      +'<div class="bar '+cls+'"><i style="width:'+pct.toFixed(1)+'%"></i></div>'
      +'<div class="sub">'+esc(t.remotePath||t.localPath)+' · '+fmt(t.done)+'/'+fmt(t.total)+speed+'</div>'
      +'<div class="sub">成功 '+t.filesOk+' · 跳过 '+t.filesSkipped+' · 失败 '+t.filesFailed+(t.message?' · '+esc(t.message):'')+'</div>';
    if(t.state==='running'||t.state==='queued'){
      var b=mkBtn('取消',function(){post('/api/transfer/cancel',{id:t.id}).then(pollTransfers).catch(function(e){alert(e.message);});});
      d.appendChild(b);
    }
    el.appendChild(d);
  });
}

/* ---------- 上传：分片 + 断点续传 ---------- */
var CHUNK=4*1024*1024;              // 单分片 4 MiB
var PENDING_KEY='fileserver.uploads.v1';
function loadPending(){try{S.pending=JSON.parse(localStorage.getItem(PENDING_KEY)||'[]')||[];}catch(e){S.pending=[];}}
function savePending(){try{localStorage.setItem(PENDING_KEY,JSON.stringify(S.pending||[]));}catch(e){}renderPending();}
function pendingOf(file,root,dir){
  for(var i=0;i<(S.pending||[]).length;i++){
    var p=S.pending[i];
    if(p.name===file.name&&p.size===file.size&&p.last===file.lastModified&&p.root===root&&p.dir===dir)return p;
  }
  return null;
}
function upsertPending(file,offset,root,dir){
  var p=pendingOf(file,root,dir);
  if(!p){p={name:file.name,size:file.size,last:file.lastModified,root:root,dir:dir,offset:0};S.pending.push(p);}
  p.offset=offset;savePending();return p;
}
function dropPending(file,root,dir){
  var p=pendingOf(file,root,dir);
  if(p){S.pending.splice(S.pending.indexOf(p),1);savePending();}
}
function renderPending(){
  var box=$('pending');if(!box)return;
  box.innerHTML='';
  (S.pending||[]).forEach(function(p){
    var d=document.createElement('div');d.className='upload';
    var pct=p.size>0?Math.min(100,p.offset*100/p.size):0;
    d.innerHTML='<div style="display:flex;gap:8px"><span style="flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap">⏸ 未完成：'+esc((p.dir?p.dir+'/':'')+p.name)+'</span><span class="size">已传 '+fmt(p.offset)+' / '+fmt(p.size)+'</span></div><div class="bar"><i style="width:'+pct.toFixed(1)+'%"></i></div>';
    d.appendChild(mkBtn('继续（重新选择该文件）',function(){S.resumeMatch=p;$('fileInput').click();}));
    d.appendChild(mkBtn('放弃',function(){var i=S.pending.indexOf(p);if(i>=0){S.pending.splice(i,1);savePending();}}));
    box.appendChild(d);
  });
}
function addUploadRow(name){
  var d=document.createElement('div');d.className='upload';
  d.innerHTML='<div style="display:flex;gap:8px"><span style="flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap">'+esc(name)+'</span><span class="size">等待</span></div><div class="bar"><i></i></div>';
  $('uploads').appendChild(d);
  return {el:d,stat:d.querySelector('.size'),fill:d.querySelector('.bar>i')};
}
/* 上传前问服务端：目标是否已存在、.part 已经收到多少字节 */
function uploadStatus(root,dir,name){
  var url='/api/upload/status?root='+root+'&dir='+encodeURIComponent(dir)+'&name='+encodeURIComponent(name);
  return new Promise(function(res,rej){
    var x=new XMLHttpRequest();x.open('GET',url);
    x.onload=function(){
      var body={};try{body=JSON.parse(x.responseText||'{}');}catch(e){}
      if(x.status===200)res(body);else rej(new Error(body.error||('HTTP '+x.status)));
    };
    x.onerror=function(){rej(new Error('网络错误'));};
    x.send();
  });
}
function uploadChunk(root,dir,name,file,offset,total,onProgress){
  return new Promise(function(res,rej){
    var x=new XMLHttpRequest();
    x.open('POST','/upload?root='+root+'&dir='+encodeURIComponent(dir)+'&name='+encodeURIComponent(name)
      +'&offset='+offset+'&total='+total);
    x.setRequestHeader('Content-Type','application/octet-stream');
    x.upload.onprogress=function(e){if(onProgress&&e.lengthComputable)onProgress(e.loaded,e.total);};
    x.onload=function(){
      var body={};try{body=JSON.parse(x.responseText||'{}');}catch(e){}
      if(x.status===200){res(body);return;}
      var err=new Error(body.error||('HTTP '+x.status));
      err.status=x.status;err.offset=body.offset;rej(err);
    };
    x.onerror=function(){var e=new Error('网络错误');e.status=0;rej(e);};
    x.send(file.slice(offset,offset+CHUNK));
  });
}
function uploadFile(file,ui,root,dir){
  if(root===undefined||root===null)root=S.root;
  if(dir===undefined||dir===null)dir=S.cwd;
  var name=file.name,total=file.size;
  var offset=0,at=Date.now(),last=0,speed=0;
  function paint(label){
    var p=total>0?Math.min(100,offset*100/total):100;
    ui.fill.style.width=p.toFixed(1)+'%';
    ui.stat.textContent=label||('上传 '+p.toFixed(0)+'% · '+fmt(offset)+'/'+fmt(total)+(speed>1?' · '+fmt(speed)+'/s':''));
  }
  function chunk(attempt){
    return uploadChunk(root,dir,name,file,offset,total,function(loaded){
      var now=Date.now(),dt=(now-at)/1000;
      if(dt>0.4){
        var inst=(loaded-last)/dt;
        if(inst>0)speed=speed>0?speed*0.6+inst*0.4:inst;
        at=now;last=loaded;
      }
      var p=total>0?Math.min(100,(offset+loaded)*100/total):100;
      ui.fill.style.width=p.toFixed(1)+'%';
      ui.stat.textContent='上传 '+p.toFixed(0)+'% · '+fmt(offset+loaded)+'/'+fmt(total)+(speed>1?' · '+fmt(speed)+'/s':'');
    }).then(function(body){
      offset=typeof body.offset==='number'?body.offset:Math.min(offset+CHUNK,total);
      at=Date.now();last=0;
      if(body.complete||offset>=total){paint('完成 · '+fmt(total));dropPending(file,root,dir);return;}
      upsertPending(file,offset,root,dir);
      return chunk(0);
    }).catch(function(err){
      // 409/断点不连续：按服务端给的实际长度校准后继续
      if(typeof err.offset==='number'&&err.offset!==offset&&err.offset<=total){
        offset=err.offset;upsertPending(file,offset,root,dir);
        return chunk(0);
      }
      if(attempt<2){
        at=Date.now();last=0;
        return new Promise(function(res){setTimeout(res,600*(attempt+1));}).then(function(){return chunk(attempt+1);});
      }
      throw err;
    });
  }
  return uploadStatus(root,dir,name).then(function(st){
    if(st.complete&&st.size===total){paint('已存在 · 跳过');dropPending(file,root,dir);return;}
    offset=Math.min(st.offset||0,total);
    if(offset>0){
      upsertPending(file,offset,root,dir);
      paint('续传 '+fmt(offset)+'/'+fmt(total));
    }
    return chunk(0);
  });
}
$('fileInput').onchange=function(ev){
  var files=Array.prototype.slice.call(ev.target.files||[]);
  if(!files.length)return;
  var chain=Promise.resolve();
  files.forEach(function(f){
    var ui=addUploadRow(f.name);
    // 优先按「继续」按钮指定的那条未完成任务匹配，其次按当前目录匹配
    var p=null;
    if(S.resumeMatch&&S.resumeMatch.name===f.name&&S.resumeMatch.size===f.size
       &&S.resumeMatch.last===f.lastModified)p=S.resumeMatch;
    if(!p)p=pendingOf(f,S.root,S.cwd);
    S.resumeMatch=null;
    var root=p?p.root:S.root,dir=p?p.dir:S.cwd;
    chain=chain.then(function(){
      return uploadFile(f,ui,root,dir).catch(function(err){
        var left=pendingOf(f,root,dir);
        ui.fill.style.width='0%';
        ui.stat.textContent='已暂停（可续传）：'+(err&&err.message?err.message:'失败')+(left?' · 已存 '+fmt(left.offset):'');
      });
    });
  });
  chain.then(function(){ev.target.value='';refreshNow();});
};

$('btnUpload').onclick=function(){$('fileInput').click();};
$('btnMkdir').onclick=function(){
  var n=prompt('新文件夹名称');if(!n)return;
  post('/api/fs/mkdir',{root:S.root,path:join(S.cwd,n)}).then(refreshNow).catch(function(e){alert(e.message);});
};
$('btnUp').onclick=function(){var p=parent(S.cwd);if(p!==null)openDir(p);};
$('btnAddRoot').onclick=function(){
  var path=prompt('输入本机绝对路径（例如 D:\\\\share 或 /srv/data）');if(!path)return;
  var label=prompt('显示名称（可留空）','')||'';
  post('/api/roots/add',{path:path,label:label}).then(function(){loadState();}).catch(function(e){alert(e.message);});
};
$('btnRemoveRoot').onclick=function(){
  if((S.state.roots||[]).length<=1){alert('至少保留一个根目录');return;}
  if(!confirm('从列表移除当前根目录？文件不会被删除'))return;
  post('/api/roots/remove',{index:S.root}).then(function(){S.root=0;loadState();openDir('');}).catch(function(e){alert(e.message);});
};
$('btnRefreshPeers').onclick=function(){loadState();pollTransfers();};
$('btnPullSel').onclick=pullSelected;
$('btnClearSel').onclick=clearSelection;
$('btnAddSeed').onclick=function(){
  var host=prompt('目标终端 IP，可带端口（例如 192.168.1.20 或 192.168.1.20:9610）');if(!host)return;
  post('/api/peers/add',{host:host}).then(function(r){S.seeds=r.seeds||[];renderSeeds();loadState();}).catch(function(e){alert(e.message);});
};
$('btnSeedAuto').onclick=function(){
  var b=this;b.disabled=true;
  post('/api/seeds/auto',{force:true}).then(function(r){
    S.seeds=r.seeds||S.seeds;renderSeeds();
    var n=(r.replaced||[]).length;
    if(n){
      var first=(r.replaced||[])[0]||{};
      flash('已替换 '+n+' 个种子：'+first.from+' → '+first.to);
    }else{
      flash('无需替换：种子节点均可用');
    }
  }).catch(function(e){flash('种子检查失败：'+e.message,true);})
   .then(function(){b.disabled=false;});
};
$('btnRefresh').onclick=function(){loadState();refreshNow();pollTransfers();fetchLogs();};
$('autoRefresh').onchange=function(){S.auto=this.checked;};

/* ---------- 运行日志面板（独立分区） ---------- */
var LOG_MAX=600;
var LOG_RANK={debug:0,info:1,warn:2,error:3};
function logAllowed(level){
  var sel=$('logLevel').value;
  if(sel==='all')return true;
  return (LOG_RANK[level]||1)>=(LOG_RANK[sel]||0);
}
function logKeyword(){return ($('logSearch').value||'').trim();}
function highlight(text,kw){
  var safe=esc(text);
  if(!kw)return safe;
  var re=new RegExp('('+kw.replace(/[.*+?^${}()|[\]\\]/g,'\\$&')+')','gi');
  return safe.replace(re,'<mark>$1</mark>');
}
function renderLogs(){
  var box=$('logList');
  var kw=logKeyword();
  var items=(S.logs||[]).filter(function(e){
    if(!logAllowed(e.level))return false;
    if(!kw)return true;
    return ((e.msg||'')+' '+(e.scope||'')+' '+e.level).toLowerCase().indexOf(kw.toLowerCase())>=0;
  });
  var html='';
  items.forEach(function(e){
    html+='<div class="logline '+e.level+'"><span class="t">'+esc(e.ts)+'</span>'
      +'<span class="lv">'+e.level+'</span>'
      +(e.scope?'<em>['+esc(e.scope)+']</em>':'')
      +'<span class="m">'+highlight(e.msg||'',kw)+'</span></div>';
  });
  box.innerHTML=html||'<div class="meta" style="padding:6px 0">暂无日志</div>';
  $('logStat').textContent=items.length+' 条'+(items.length!==(S.logs||[]).length?('（共 '+(S.logs||[]).length+'）'):'');
  if($('logAuto').checked)box.scrollTop=box.scrollHeight;
}
function updateLogBadge(){
  var b=$('logBadge');
  var n=S.logUnread||0;
  b.textContent=n;
  b.className='badge'+(n>0?' hot':'');
}
function fetchLogs(){
  var since=(S.logSeq===null||S.logSeq===undefined)?-1:S.logSeq;
  api('/api/logs?since='+since+'&limit=300').then(function(d){
    var list=d.entries||[];
    if(list.length){
      (S.logs=S.logs||[]).push.apply(S.logs,list);
      if(S.logs.length>LOG_MAX)S.logs=S.logs.slice(-LOG_MAX);
      if($('logDock').classList.contains('collapsed')){
        var unread=0;
        list.forEach(function(e){if(e.level==='warn'||e.level==='error')unread++;});
        S.logUnread=(S.logUnread||0)+unread;
        updateLogBadge();
      }
      renderLogs();
    }
    S.logSeq=d.last;
  }).catch(function(){});
}
function setLogsOpen(open){
  var dock=$('logDock');
  dock.classList.toggle('collapsed',!open);
  $('btnLogToggle').textContent=(open?'▾ 运行日志':'▸ 运行日志');
  if(open){S.logUnread=0;updateLogBadge();renderLogs();}
}
$('btnLogToggle').onclick=function(){setLogsOpen($('logDock').classList.contains('collapsed'));};
$('btnLogs').onclick=$('btnLogToggle').onclick;
$('logLevel').onchange=renderLogs;
$('logSearch').oninput=renderLogs;
$('logAuto').onchange=function(){if(this.checked){var b=$('logList');b.scrollTop=b.scrollHeight;}};
$('btnLogClear').onclick=function(){S.logs=[];renderLogs();};
$('logList').onscroll=function(){
  var b=this;
  var atBottom=b.scrollHeight-b.scrollTop-b.clientHeight<24;
  if($('logAuto').checked!==atBottom)$('logAuto').checked=atBottom;
};

/* ---------- 任务抽屉 / 浮动提示 ---------- */
function setDrawer(open){$('taskDrawer').classList.toggle('open',open);}
$('btnTasks').onclick=function(){setDrawer(!$('taskDrawer').classList.contains('open'));};
$('btnDrawerClose').onclick=function(){setDrawer(false);};
function updateTaskBadge(){
  var n=(S.transfers||[]).filter(function(t){return t.state==='running'||t.state==='queued';}).length;
  var b=$('taskBadge');
  b.textContent=n;
  b.className='badge'+(n>0?' hot':'');
  $('drawerStat').textContent=n?('进行中 '+n+' / 共 '+(S.transfers||[]).length):('共 '+((S.transfers||[]).length)+' 条');
}
var TOASTS={};
function dismissToast(id){
  var rec=TOASTS[id];
  if(!rec)return;
  if(rec.el.parentNode)rec.el.parentNode.removeChild(rec.el);
  delete TOASTS[id];
}
function ensureToast(t){
  if(TOASTS[t.id])return TOASTS[t.id];
  var el=document.createElement('div');el.className='toast';
  el.innerHTML='<div class="tt"><b></b><span class="pct"></span></div>'
    +'<div class="tbar"><i></i></div><div class="tsub"></div><div class="tacts"></div>';
  el.querySelector('.tt b').textContent=(t.actionText||'传输')+' · '+(t.peerName||'');
  var acts=el.querySelector('.tacts');
  var det=document.createElement('button');det.textContent='详情';
  det.onclick=function(){setDrawer(true);};
  var cl=document.createElement('button');cl.textContent='关闭';
  cl.onclick=function(){dismissToast(t.id);};
  acts.appendChild(det);acts.appendChild(cl);
  $('toasts').appendChild(el);
  var rec={el:el,timer:null};
  TOASTS[t.id]=rec;
  var kids=$('toasts').children;
  if(kids.length>4)$('toasts').removeChild(kids[0]);
  return rec;
}
function syncToasts(){
  (S.transfers||[]).forEach(function(t){
    var running=(t.state==='running'||t.state==='queued');
    var rec=TOASTS[t.id];
    if(!rec&&!running&&t.state!=='failed')return;   // 历史已完成任务不弹
    rec=rec||ensureToast(t);
    var pct=t.total>0?Math.min(100,t.done*100/t.total):(t.state==='done'?100:0);
    rec.el.querySelector('.tbar>i').style.width=pct.toFixed(1)+'%';
    var pctEl=rec.el.querySelector('.pct');
    var sub=rec.el.querySelector('.tsub');
    if(t.state==='done'){
      rec.el.className='toast ok';
      pctEl.textContent='完成';
      sub.textContent='成功 '+(t.filesOk||0)+' 个'+(t.filesFailed?('，失败 '+t.filesFailed+' 个'):'')
        +(t.total?(' · '+fmt(t.total)):'');
      if(!rec.timer)rec.timer=setTimeout(function(){dismissToast(t.id);},4000);
    }else if(t.state==='failed'){
      rec.el.className='toast bad';
      pctEl.textContent='失败';
      sub.textContent=t.message||'传输失败，可在任务中重试';
    }else{
      rec.el.className='toast';
      pctEl.textContent=pct.toFixed(0)+'%';
      sub.textContent=(t.currentFile||t.remotePath||'')+(t.state==='queued'?' · 排队中':'');
    }
  });
}

function tick(){
  var d=new Date();$('clock').textContent=d.toLocaleTimeString();
  loadState();pollTransfers();
  if(S.auto&&!document.hidden)openDir(S.cwd);
}
loadPending();renderPending();
loadPicked();
openDir('');
loadState();pollTransfers();fetchLogs();loadAutostart();loadCloud();loadDist();
setLogsOpen(window.innerWidth>1000);
setInterval(function(){loadState();pollTransfers();},2500);
setInterval(loadCloud,5000);
setInterval(loadDist,2500);
setInterval(function(){if(S.auto&&!document.hidden&&!S.busy)openDir(S.cwd);},4000);
setInterval(function(){$('clock').textContent=new Date().toLocaleTimeString();},1000);
setInterval(fetchLogs,1500);
</script></body></html>)HTML";
