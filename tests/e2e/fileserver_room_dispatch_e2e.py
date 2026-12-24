#!/usr/bin/env python3
"""文件服务器房间分发 Web 页面与主播/分播直连拉取端到端验证。

覆盖：
  RD-01 新页面在旧栈与 Drogon 栈均以 text/html 内联返回，单来源单房间根目录
  RD-02 音视频管理服务器 CORS 预检与响应头（旧栈 + Drogon）
  RD-03 房间目录初始化与音频/视频/灯光分类隔离
  RD-04 本地上传/下载文件服务器房间目录二进制一致
  RD-05 /api/state 暴露 sdkGuid 与 proto 端口，fileserver-pull 轻量通知契约
  RD-06 接入服务器 /api/clients 免登录 CORS（旧栈 + Drogon）
  RD-07 页面左栏按房间分组并展示 IP/名称/ID/账号/连接时间/在线时长
  RD-08 主播与分播各自直连 FileServer（19605）多文件勾选拉取，SHA-256 一致且
        每个文件真实进度/成功回执进入 /api/dispatch-progress
  RD-09 页面浮动卡片与真实进度/成功/失败状态渲染能力
  RD-10 文件行显示大小/修改时间与下载/推送/重命名/删除操作，中文名大文件分片续传
  RD-11 关闭浮动卡片后写入黑名单，WS/轮询不再重建已关闭卡片

用法：python3 tests/e2e/fileserver_room_dispatch_e2e.py [--host 127.0.0.1]
"""
import argparse
import hashlib
import http.client
import json
import os
import subprocess
import sys
import time
import urllib.parse
import urllib.request


def fetch(port, method, path, body=None, headers=None, timeout=15):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    hdrs = dict(headers or {})
    if body is not None and "Content-Type" not in hdrs:
        hdrs["Content-Type"] = "application/json"
    payload = body if isinstance(body, bytes) else (
        json.dumps(body).encode("utf-8") if body is not None else None)
    conn.request(method, path, payload, hdrs)
    resp = conn.getresponse()
    data = resp.read()
    out_headers = {k.lower(): v for k, v in resp.getheaders()}
    status = resp.status
    conn.close()
    return status, data, out_headers


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    args = ap.parse_args()
    results = []

    def check(case, ok, detail=""):
        results.append((case, bool(ok), detail))
        print("%s %-6s %s" % ("PASS" if ok else "FAIL", case, detail))

    fs, fs_drogon = 19606, 19638
    av, av_drogon = 19610, 19635
    access, access_drogon = 18080, 19636
    page = "/raw?root=0&path=.web/room-dispatch.html"

    # RD-01: standalone page served inline on both stacks, single room root
    ok = True
    detail = ""
    for port in (fs, fs_drogon):
        s, b, h = fetch(port, "GET", page)
        txt = b.decode("utf-8", "replace")
        if (s != 200 or "text/html" not in h.get("content-type", "")
                or "房间分发控制台" not in txt or "在线终端" not in txt
                or "房间文件库" not in txt or "分发控制台" not in txt
                or "sourceTabs" in txt or "roomSelect" not in txt
                or "音视频房间媒体目录" in txt):
            ok = False
            detail = "port=%d status=%d ct=%s" % (port, s, h.get("content-type"))
    check("RD-01", ok, detail or "双栈内联返回 HTML，统一房间切换与单房间根目录")

    # RD-02: CORS on AV server (legacy + Drogon)
    ok = True
    detail = ""
    for port in (av, av_drogon):
        s, _, h = fetch(port, "OPTIONS", "/api/rooms",
                        headers={"Origin": "http://192.168.1.13:19606",
                                 "Access-Control-Request-Method": "POST"})
        s2, _, h2 = fetch(port, "GET", "/api/rooms",
                          headers={"Origin": "http://192.168.1.13:19606"})
        allowed = {"*", "http://192.168.1.13:19606"}
        if (s not in (200, 204) or h.get("access-control-allow-origin") not in allowed
                or s2 != 200 or h2.get("access-control-allow-origin") not in allowed):
            ok = False
            detail = "port=%d OPTIONS=%d/%s GET=%d/%s" % (
                port, s, h.get("access-control-allow-origin"),
                s2, h2.get("access-control-allow-origin"))
    check("RD-02", ok, detail or "旧栈/Drogon 预检与 GET 均返回 CORS")

    # RD-03: room directory init and category isolation
    s, b, _ = fetch(av, "GET", "/api/rooms")
    rooms = json.loads(b.decode("utf-8"))
    room = rooms[0]
    room_dir = "room-%d-%d" % (room["roomId"], room["groupId"])
    ok = True
    for cat in ("音频", "视频", "灯光"):
        s, b, _ = fetch(fs, "POST", "/api/fs/mkdir",
                        {"root": 0, "path": room_dir + "/" + cat})
        s2, b2, _ = fetch(fs, "GET", "/api/tree?root=0&path=" +
                          urllib.parse.quote(room_dir + "/" + cat))
        if s != 200 or s2 != 200 or not json.loads(b2.decode("utf-8")).get("ok"):
            ok = False
    check("RD-03", ok, "房间目录 %s/{音频,视频,灯光} 初始化与分类列举通过" % room_dir)

    # RD-04: upload/download binary parity in room-scoped directory
    tag = "%d-%d" % (int(time.time()), os.getpid())
    name = "room-dispatch-%s.bin" % tag
    payload = ("dispatch-payload-%s-" % tag).encode("utf-8") * 128
    rel = room_dir + "/音频/" + name
    s, b, _ = fetch(fs, "POST", "/upload?dir=" + urllib.parse.quote(room_dir + "/音频") +
                    "&name=" + name,
                    payload, headers={"Content-Type": "application/octet-stream"})
    upload_ok = s == 200 and json.loads(b.decode("utf-8")).get("ok")
    s2, b2, h2 = fetch(fs, "GET", "/download?path=" + urllib.parse.quote(rel))
    download_ok = (s2 == 200 and b2 == payload
                   and "content-disposition" in h2
                   and hashlib.sha256(b2).digest() == hashlib.sha256(payload).digest())
    s3, b3, _ = fetch(fs, "GET", "/api/tree?root=0&path=" +
                      urllib.parse.quote(room_dir + "/视频"))
    isolated = s3 == 200 and not any(e["name"] == name for e in json.loads(b3.decode("utf-8")).get("entries", []))
    check("RD-04", upload_ok and download_ok and isolated,
          "上传/下载 SHA256 一致，分类隔离通过")

    # RD-05: /api/state sdkGuid + fileserver-pull lightweight notice contract
    s, b, _ = fetch(fs, "GET", "/api/state")
    fstate = json.loads(b.decode("utf-8")) if s == 200 else {}
    fs_guid = fstate.get("sdkGuid", "")
    fs_port = (fstate.get("ports") or {}).get("proto")
    s2, b2, _ = fetch(av, "POST", "/api/file-command",
                      {"kind": "file.command", "op": "fileserver-pull",
                       "groupId": room["groupId"], "roomId": room["roomId"],
                       "roomDir": room_dir, "targetGuid": "guid-offline-probe",
                       "fileserverHost": "127.0.0.1", "fileserverPort": fs_port,
                       "fileserverGuid": fs_guid,
                       "files": [{"category": "音频", "path": name, "size": len(payload)}]})
    notice = json.loads(b2.decode("utf-8")) if s2 == 200 else {}
    contract_ok = (bool(fs_guid) and fs_port == 19605 and s2 == 200
                   and notice.get("kind") == "file.command.resp"
                   and notice.get("op") == "fileserver-pull"
                   and notice.get("targetGuid") == "guid-offline-probe")
    check("RD-05", contract_ok,
          "sdkGuid=%s proto=%s 轻量通知契约通过（离线目标明确拒绝）" % (fs_guid, fs_port))

    # RD-06: access server /api/clients CORS (legacy + Drogon)
    ok = True
    detail = ""
    allowed = {"*", "http://192.168.1.13:19606"}
    for port in (access, access_drogon):
        s, _, h = fetch(port, "OPTIONS", "/api/clients",
                        headers={"Origin": "http://192.168.1.13:19606",
                                 "Access-Control-Request-Method": "GET"})
        s2, b2, h2 = fetch(port, "GET", "/api/clients",
                           headers={"Origin": "http://192.168.1.13:19606"})
        try:
            clients = json.loads(b2.decode("utf-8")).get("clients", [])
        except Exception:
            clients = []
        identity = all(k in clients[0] for k in ("guid", "name", "account", "ip", "mac",
                                                  "connectedAt", "onlineSeconds")) if clients else True
        if (s not in (200, 204) or h.get("access-control-allow-origin") not in allowed
                or s2 != 200 or h2.get("access-control-allow-origin") not in allowed
                or not identity):
            ok = False
            detail = "port=%d OPTIONS=%d/%s GET=%d/%s identity=%s" % (
                port, s, h.get("access-control-allow-origin"),
                s2, h2.get("access-control-allow-origin"), identity)
    check("RD-06", ok, detail or "接入服务器双栈免登录 /api/clients 支持 CORS 且含完整身份字段")

    # RD-07: page groups terminals by room and merges access-client identity by GUID
    s, b, _ = fetch(fs, "GET", page)
    txt = b.decode("utf-8", "replace")
    required = [
        "roomSelect", "S.groupId = Number(e.target.value)", "accessBase", "cfgAccess",
        "accessClients", "accessByGuid", "S.accessByGuid.get(m.guid)",
        "ID '+esc(m.guid)", "账号 '+esc(m.account||c.account",
        "IP '+esc(c.ip", "MAC '+esc(c.mac", "连接 '+(c.connectedAt",
        "fmtOnline(c.onlineSeconds)", "fileserver-pull", "sdkGuid",
    ]
    missing = [token for token in required if token not in txt]
    check("RD-07", s == 200 and not missing,
          "统一房间切换 + GUID 关联 IP/名称/ID/账号/连接时间/在线时长" if not missing
          else "缺失标记: %s" % ",".join(missing))

    # RD-08: real primary + replica direct pull from FileServer TCP 19605
    bin_player = "/home/xong/SHarePanelPlayerGroupServer/build-linux/sharepanel-player"
    cfg_dir = "/home/xong/SHarePanelPlayerGroupServer/config"
    media_base = "/home/xong/.local/share/SharePanel/sharepanel-player/player-media"
    guids = ("guid-primary-player", "guid-replica-1")
    direct_name = "fs-direct-%s.bin" % tag
    direct_rel = room_dir + "/音频/" + direct_name
    direct_payload = ("direct-%s-" % tag).encode("utf-8") * 60000
    expected_sha = hashlib.sha256(direct_payload).hexdigest()
    direct_name2 = "fs-direct2-%s.bin" % tag
    direct_rel2 = room_dir + "/视频/" + direct_name2
    direct_payload2 = ("direct2-%s-" % tag).encode("utf-8") * 120000
    expected_sha2 = hashlib.sha256(direct_payload2).hexdigest()
    batch_id = "rd08-" + tag
    procs = []
    try:
        s, b, _ = fetch(fs, "POST", "/upload?dir=" +
                        urllib.parse.quote(room_dir + "/音频") + "&name=" + direct_name,
                        direct_payload, headers={"Content-Type": "application/octet-stream"})
        upload_direct = s == 200 and json.loads(b.decode("utf-8")).get("ok")
        s2, b2, _ = fetch(fs, "POST", "/upload?dir=" +
                          urllib.parse.quote(room_dir + "/视频") + "&name=" + direct_name2,
                          direct_payload2, headers={"Content-Type": "application/octet-stream"})
        upload_direct = upload_direct and s2 == 200 and json.loads(b2.decode("utf-8")).get("ok")

        if os.path.isfile(bin_player) and os.path.isdir(cfg_dir):
            # 若已有外部主播/分播在线，直接复用，避免同 GUID 重复进程冲突。
            s0, b0, _ = fetch(av, "GET", "/api/players")
            already_online = []
            for view in json.loads(b0.decode("utf-8")):
                if view.get("groupId") == room["groupId"]:
                    already_online = [m["guid"] for m in view.get("members", [])]
            if not all(g in already_online for g in guids):
                for cfg in ("player-primary.local.json", "player-replica-1.local.json"):
                    log = open("/tmp/sp-rd08-" + cfg + ".log", "wb")
                    env = dict(os.environ, QT_QPA_PLATFORM="offscreen")
                    p = subprocess.Popen([bin_player, "--config", cfg_dir + "/" + cfg],
                                         stdout=log, stderr=subprocess.STDOUT,
                                         env=env, start_new_session=True)
                    procs.append((p, log))
            deadline = time.time() + 20
            online = []
            while time.time() < deadline:
                s, b, _ = fetch(av, "GET", "/api/players")
                for view in json.loads(b.decode("utf-8")):
                    if view.get("groupId") == room["groupId"]:
                        online = [m["guid"] for m in view.get("members", [])]
                if all(g in online for g in guids):
                    break
                time.sleep(0.4)
            files = [{"category": "音频", "path": direct_name, "size": len(direct_payload)},
                     {"category": "视频", "path": direct_name2, "size": len(direct_payload2)}]
            dispatched = {}
            if all(g in online for g in guids):
                for guid in guids:
                    s, b, _ = fetch(av, "POST", "/api/file-command",
                                    {"kind": "file.command", "op": "fileserver-pull",
                                     "batchId": batch_id,
                                     "groupId": room["groupId"], "roomId": room["roomId"],
                                     "roomDir": room_dir, "targetGuid": guid,
                                     "fileserverHost": "127.0.0.1",
                                     "fileserverPort": fs_port,
                                     "fileserverGuid": fs_guid,
                                     "files": files})
                    j = json.loads(b.decode("utf-8")) if s == 200 else {}
                    dispatched[guid] = bool(j.get("ok") and j.get("dispatched"))
            received = {}
            deadline = time.time() + 25
            while time.time() < deadline:
                for guid in guids:
                    for cat, name, sha in (("音频", direct_name, expected_sha),
                                           ("视频", direct_name2, expected_sha2)):
                        key = (guid, name)
                        path = os.path.join(media_base, guid, cat, name)
                        if key not in received and os.path.isfile(path):
                            data = open(path, "rb").read()
                            if hashlib.sha256(data).hexdigest() == sha:
                                received[key] = len(data)
                if len(received) == len(guids) * 2:
                    break
                time.sleep(0.4)
            # 真实进度与成功回执：2 终端 × 2 文件 = 4 条 done 记录
            done_entries = []
            deadline = time.time() + 25
            while time.time() < deadline:
                sp, bp, _ = fetch(av, "GET", "/api/dispatch-progress?batchId=" +
                                  urllib.parse.quote(batch_id))
                entries = json.loads(bp.decode("utf-8")).get("entries", []) if sp == 200 else []
                done_entries = [e for e in entries if e.get("state") == "done"
                                and float(e.get("ratio", 0)) >= 0.999]
                if len(done_entries) == len(guids) * 2:
                    break
                time.sleep(0.3)
            progress_ok = (len(done_entries) == len(guids) * 2 and
                           {(e["guid"], e["path"]) for e in done_entries} ==
                           {(g, n) for g in guids for n in (direct_name, direct_name2)})
            chunk_ok = True
            for cfg in ("player-primary.local.json", "player-replica-1.local.json"):
                txt = ""
                for path in ("/tmp/sp-rd08-" + cfg + ".log",
                             "/home/xong/logs/supervisor/" +
                             cfg.replace(".local.json", "") + ".out.log"):
                    try:
                        txt += open(path, "r", encoding="utf-8", errors="replace").read()
                    except Exception:
                        pass
                if not any(("chunk=%d" % c) in txt
                           for c in (262144, 524288, 1048576)):
                    chunk_ok = False
            check("RD-08", upload_direct and len(dispatched) == len(guids)
                  and all(dispatched.values()) and len(received) == len(guids) * 2
                  and progress_ok and chunk_ok,
                  "2 终端 × 2 文件直连 19605 大包拉取与真实进度回执=%d/%d 分级包=%s" %
                  (len(done_entries), len(guids) * 2, chunk_ok))
        else:
            check("RD-08", False, "未找到 sharepanel-player 可执行文件")
    finally:
        for p, log in procs:
            p.terminate()
            try:
                p.wait(timeout=5)
            except Exception:
                p.kill()
            log.close()
        for guid in guids:
            for cat, name in (("音频", direct_name), ("视频", direct_name2)):
                dst = os.path.join(media_base, guid, cat, name)
                if os.path.isfile(dst):
                    os.remove(dst)
        fetch(fs, "POST", "/api/fs/delete", {"root": 0, "path": rel})
        fetch(fs, "POST", "/api/fs/delete", {"root": 0, "path": direct_rel})
        fetch(fs, "POST", "/api/fs/delete", {"root": 0, "path": direct_rel2})

    # RD-09: floating progress cards wired to real /api/dispatch-progress + WS tick
    s, b, _ = fetch(fs, "GET", page)
    txt = b.decode("utf-8", "replace")
    required = ["pushCards", "upsertCard", "applyProgress", "renderCards",
                "pollDispatchProgress", "dispatchProgress", "/api/dispatch-progress",
                "batchId", "推送成功", "推送失败", "推送中"]
    missing = [token for token in required if token not in txt]
    check("RD-09", s == 200 and not missing,
          "浮动卡片按文件显示真实进度与成功/失败信息" if not missing
          else "缺失标记: %s" % ",".join(missing))

    # RD-10: file row metadata/actions + Chinese-name chunked resumable upload
    s, b, _ = fetch(fs, "GET", page)
    txt = b.decode("utf-8", "replace")
    required = ["fmtTime", "mtime:e.mtime", 'data-act="dl"', 'data-act="push"',
                'data-act="rename"', 'data-act="del"', "/api/upload/status",
                "pushOne", "renameOne", "deleteOne", "/api/fs/rename",
                "uploadChunkSize", "kind:'upload'", "上传成功", "上传失败", "上传中"]
    missing = [token for token in required if token not in txt]
    cn_name = "8,数之路云平台如何在平台上创建MODBUS协议设备.mp4"
    cn_rel = room_dir + "/视频/" + cn_name
    renamed = "8,数之路云平台如何在平台上创建MODBUS协议设备-renamed.mp4"
    renamed_rel = room_dir + "/视频/" + renamed
    cn_payload = ("cn-video-%s-" % tag).encode("utf-8") * 120000
    cn_sha = hashlib.sha256(cn_payload).hexdigest()
    chunk_size = 1024 * 1024
    chunk_ok = True
    try:
        offset = 0
        while offset < len(cn_payload):
            blob = cn_payload[offset:offset + chunk_size]
            q = ("/upload?dir=" + urllib.parse.quote(room_dir + "/视频") +
                 "&name=" + urllib.parse.quote(cn_name) +
                 "&offset=%d&total=%d" % (offset, len(cn_payload)))
            su, bu, _ = fetch(fs, "POST", q, blob,
                              headers={"Content-Type": "application/octet-stream"})
            j = json.loads(bu.decode("utf-8")) if su == 200 else {}
            if su != 200 or not j.get("ok"):
                chunk_ok = False
                break
            offset = int(j.get("offset", offset + len(blob)))
        st, sb, _ = fetch(fs, "GET", "/api/upload/status?dir=" +
                          urllib.parse.quote(room_dir + "/视频") + "&name=" +
                          urllib.parse.quote(cn_name))
        status = json.loads(sb.decode("utf-8")) if st == 200 else {}
        dl_s, dl_b, _ = fetch(fs, "GET", "/download?path=" + urllib.parse.quote(cn_rel))
        cn_ok = (chunk_ok and status.get("complete") and
                 status.get("size") == len(cn_payload) and dl_s == 200 and
                 hashlib.sha256(dl_b).hexdigest() == cn_sha)
        tr_s, _, _ = fetch(fs, "POST", "/api/fs/rename",
                           {"root": 0, "from": cn_rel, "to": renamed_rel})
        tree_s, tree_b, _ = fetch(fs, "GET", "/api/tree?root=0&path=" +
                                  urllib.parse.quote(room_dir + "/视频"))
        entries = json.loads(tree_b.decode("utf-8")).get("entries", []) if tree_s == 200 else []
        renamed_entry = next((e for e in entries if e.get("name") == renamed), None)
        rename_ok = (tr_s == 200 and renamed_entry is not None and
                     renamed_entry.get("mtime", 0) > 0 and
                     renamed_entry.get("size") == len(cn_payload))
    finally:
        fetch(fs, "POST", "/api/fs/delete", {"root": 0, "path": cn_rel})
        fetch(fs, "POST", "/api/fs/delete", {"root": 0, "path": renamed_rel})
    check("RD-10", s == 200 and not missing and cn_ok and rename_ok,
          "文件大小/修改时间与四项操作齐全，中文名分片上传 SHA256 与重命名通过"
          if (not missing and cn_ok and rename_ok) else
          "缺失标记=%s 分片=%s 重命名=%s" % (",".join(missing), cn_ok, rename_ok))

    # RD-11: dismissed floating cards stay dismissed despite retained server progress
    s, b, _ = fetch(fs, "GET", page)
    txt = b.decode("utf-8", "replace")
    required = ["dismissedCards: new Map()", "function dismissCard(",
                "function isDismissed(", "if(isDismissed(key)) return;",
                "el.onclick = ()=>dismissCard(el.dataset.close);",
                "if(isDismissed(key)) continue;", "40 * 60 * 1000"]
    missing = [token for token in required if token not in txt]
    ds, db, _ = fetch(av, "GET", "/api/dispatch-progress")
    retained = ds == 200 and len(json.loads(db.decode("utf-8")).get("entries", [])) > 0
    check("RD-11", s == 200 and not missing and retained,
          "关闭卡片写入黑名单并拦截 WS/轮询重建（服务端进度仍保留）"
          if (not missing and retained) else
          "缺失标记=%s 服务端进度保留=%s" % (",".join(missing), retained))

    passed = sum(1 for _, ok, _ in results if ok)
    print("SUMMARY: %d/%d PASS" % (passed, len(results)))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
