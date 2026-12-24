#!/usr/bin/env python3
"""Isolated E2E for AV management file plane, TV wall and local replica.

Uses a temporary SQLite directory DB and unused ports; never touches the
production PostgreSQL database or running systemd services.

Covers FM-01..FM-07, FV-01..FV-05, LR-01..LR-03, RL-01..RL-02 and UI-01..UI-07.
"""
import argparse
import hashlib
import json
import os
import shutil
import signal
import socket
import sqlite3
import struct
import subprocess
import sys
import time
import urllib.request

MAGIC = b"SPGROUP1\n"


def parse_args():
    default_bin = ("D:/CodeBudd/SHarePanelPlayerGroupServer/build"
                   if os.name == "nt"
                   else "/home/xong/SHarePanelPlayerGroupServer/build-linux")
    default_center = ("D:/CodeBudd/SHarePanelServer/dist/g2/bin/"
                      "sharepanel-node.exe"
                      if os.name == "nt"
                      else "/home/xong/SHarePanelServer/build-linux/apps/"
                           "sharepanel-node/sharepanel-node")
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin-dir", default=default_bin)
    ap.add_argument("--center-bin", default=default_center)
    ap.add_argument("--src-db", default="D:/CodeBudd/SHarePanelServer/sharepanel_groups.sqlite3"
                    if os.name == "nt"
                    else "/home/xong/SHarePanelServer/sharepanel_groups.sqlite3")
    ap.add_argument("--work-dir", default="/tmp/spgs-av-e2e" if os.name != "nt"
                    else "D:/CodeBudd/SHarePanelPlayerGroupServer/build/av-e2e")
    ap.add_argument("--center-port", type=int, default=29700)
    ap.add_argument("--room-1002-client", type=int, default=29704)
    ap.add_argument("--room-1002-control", type=int, default=29702)
    ap.add_argument("--room-1003-client", type=int, default=29714)
    ap.add_argument("--room-1003-control", type=int, default=29712)
    ap.add_argument("--monitor-port", type=int, default=29710)
    ap.add_argument("--monitor-ws-port", type=int, default=29711)
    ap.add_argument("--report", default=None)
    return ap.parse_args()


def frame(port, obj, timeout=4.0):
    payload = MAGIC + json.dumps(obj, separators=(",", ":")).encode("utf-8")
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as sock:
        sock.settimeout(timeout)
        sock.sendall(struct.pack(">I", len(payload)) + payload)
        header = b""
        while len(header) < 4:
            chunk = sock.recv(4 - len(header))
            if not chunk:
                raise RuntimeError("connection closed before frame header")
            header += chunk
        size = struct.unpack(">I", header)[0]
        body = b""
        while len(body) < size:
            chunk = sock.recv(size - len(body))
            if not chunk:
                break
            body += chunk
        if not body.startswith(MAGIC):
            raise RuntimeError("unexpected group control magic")
        return json.loads(body[len(MAGIC):].decode("utf-8"))


def control_line(port, obj, timeout=6.0):
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as sock:
        sock.settimeout(timeout)
        sock.sendall(json.dumps(obj, separators=(",", ":")).encode("utf-8") + b"\n")
        buf = b""
        while b"\n" not in buf:
            chunk = sock.recv(65536)
            if not chunk:
                break
            buf += chunk
        return json.loads(buf.split(b"\n")[0].decode("utf-8").strip())


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def http_get(url, timeout=4.0):
    with urllib.request.urlopen(url, timeout=timeout) as response:
        return response.status, response.headers.get("Content-Type", ""), response.read()


def http_post(url, obj, timeout=8.0):
    data = json.dumps(obj, separators=(",", ":")).encode("utf-8")
    req = urllib.request.Request(
        url, data=data, headers={"Content-Type": "application/json"}, method="POST")
    with urllib.request.urlopen(req, timeout=timeout) as response:
        return response.status, json.loads(response.read().decode("utf-8"))


def prepare_db(src_db, dst_db):
    shutil.copyfile(src_db, dst_db)
    conn = sqlite3.connect(dst_db)
    now = int(time.time() * 1_000_000)
    conn.execute(
        "INSERT OR REPLACE INTO groups "
        "(group_account,group_id,display_name,password_salt,password_hash,"
        "iterations,created_us,enabled,program_type_id) "
        "SELECT ?,1003,?,password_salt,password_hash,iterations,?,enabled,"
        "program_type_id FROM groups WHERE group_id=1002",
        ("player-gs-admin-1003", "PlayerGroupServer1003", now),
    )
    conn.execute(
        "INSERT INTO roles (group_id,role_id,name,created_us) "
        "SELECT 1003,role_id,name,? FROM roles WHERE group_id=1002",
        (now,),
    )
    rows = conn.execute(
        "SELECT account,guid,display_name,password_salt,password_hash,iterations,"
        "enabled,created_us,program_type_id,group_role,role_id "
        "FROM client_accounts WHERE group_id=1002"
    ).fetchall()
    for row in rows:
        (account, guid, display, salt, pw_hash, iters, enabled, created,
         ptype, role, role_id) = row
        conn.execute(
            "INSERT OR REPLACE INTO client_accounts "
            "(account,guid,group_id,display_name,password_salt,password_hash,"
            "iterations,enabled,created_us,program_type_id,group_role,role_id) "
            "VALUES (?,?,1003,?,?,?,?,?,?,?,?,?)",
            (account + "-1003", guid + "-1003", display + "-1003", salt, pw_hash,
             iters, enabled, created, ptype, role, role_id),
        )
    # Local replica uses the same password hash as player-replica-1.
    row = conn.execute(
        "SELECT password_salt,password_hash,iterations,program_type_id,"
        "group_role,role_id FROM client_accounts "
        "WHERE group_id=1002 AND account='player-replica-1'"
    ).fetchone()
    if row:
        salt, pw_hash, iters, ptype, role, role_id = row
        conn.execute(
            "INSERT OR REPLACE INTO client_accounts "
            "(account,guid,group_id,display_name,password_salt,password_hash,"
            "iterations,enabled,created_us,program_type_id,group_role,role_id) "
            "VALUES (?,?,1002,?,?,?,?,1,?,?,?,?)",
            ("player-local-replica-1002", "guid-local-replica-1002",
             "LocalReplica1002", salt, pw_hash, iters, now, ptype, role, role_id),
        )
        conn.execute(
            "INSERT OR REPLACE INTO client_accounts "
            "(account,guid,group_id,display_name,password_salt,password_hash,"
            "iterations,enabled,created_us,program_type_id,group_role,role_id) "
            "VALUES (?,?,1002,?,?,?,?,1,?,?,?,?)",
            ("player-replica-3", "guid-replica-3", "Replica3", salt, pw_hash,
             iters, now, ptype, role, role_id),
        )
    conn.execute(
        "INSERT OR REPLACE INTO group_servers "
        "(group_id,account,guid,enabled,created_us) VALUES (1003,?,?,1,?)",
        ("player-gs-mgmt-1003", "guid-player-gs-mgmt-1003", now),
    )
    conn.commit()
    conn.close()


def wait_for_log(path, needle, timeout=20.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                if needle in f.read():
                    return True
        time.sleep(0.2)
    return False


def wait_for_file(path, timeout=10.0, min_size=1):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.isfile(path) and os.path.getsize(path) >= min_size:
            return True
        time.sleep(0.2)
    return False


def wait_for_http_json(url, predicate, timeout=15.0):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        try:
            _, _, body = http_get(url)
            obj = json.loads(body.decode("utf-8"))
            if predicate(obj):
                return True, obj
            last = obj
        except Exception as exc:
            last = repr(exc)
        time.sleep(0.3)
    return False, last


def file_cmd(port, group_id, op, category, path, target_guid="", extra=None):
    obj = {
        "kind": "file.command",
        "groupId": group_id,
        "op": op,
        "category": category,
        "path": path,
        "targetGuid": target_guid,
        "requestId": "e2e-" + op,
    }
    if extra:
        obj.update(extra)
    return control_line(port, obj)


def main():
    args = parse_args()
    work = args.work_dir
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work + "/data/state", exist_ok=True)
    db_path = work + "/center.sqlite3"
    prepare_db(args.src_db, db_path)

    room_cfg = {
        "dataRoot": work + "/data",
        "lightingDir": work + "/data/lighting",
        "stateDb": work + "/data/state/rooms.db",
        "dbDriver": "sqlite",
        "db": db_path,
        "dispatchToken": "player-gs-token",
        "centerHost": "127.0.0.1",
        "centerPort": args.center_port,
        "centerClientHost": "127.0.0.1",
        "statusTimeoutMs": 6000,
        "maxRooms": 8,
        "maxReplicasPerRoom": 2,
        "monitorWebPort": args.monitor_port,
        "monitorWebWsPort": args.monitor_ws_port,
        "rooms": [
            {
                "roomId": 1,
                "groupId": 1002,
                "clientPort": args.room_1002_client,
                "controlPort": args.room_1002_control,
                "account": "player-gs-mgmt",
                "password": "player-gs-secret",
                "guid": "guid-player-gs-mgmt",
                "primaryGuid": "guid-primary-player",
                "unitId": 2,
                "localReplica": {
                    "enabled": True,
                    "account": "player-local-replica-1002",
                    "password": "player-replica-1-secret",
                    "guid": "guid-local-replica-1002",
                    "name": "LocalReplica1002",
                    "preview": "status-card",
                    "previewAllPlayers": True,
                },
            },
            {
                "roomId": 2,
                "groupId": 1003,
                "clientPort": args.room_1003_client,
                "controlPort": args.room_1003_control,
                "account": "player-gs-mgmt-1003",
                "password": "player-gs-secret",
                "guid": "guid-player-gs-mgmt-1003",
                "primaryGuid": "guid-primary-player-1003",
                "unitId": 3,
            },
        ],
    }
    cfg_path = work + "/rooms.json"
    with open(cfg_path, "w", encoding="utf-8") as f:
        json.dump(room_cfg, f, indent=2)

    exe = ".exe" if os.name == "nt" else ""
    room_bin = args.bin_dir + "/sharepanel-player-group-server" + exe
    player_bin = args.bin_dir + "/sharepanel-player" + exe
    procs = []
    logs = []

    def spawn(name, argv):
        log = open(work + "/" + name + ".log", "wb")
        logs.append(log)
        proc = subprocess.Popen(
            argv, stdout=log, stderr=subprocess.STDOUT, cwd=work,
            start_new_session=(os.name != "nt"))
        procs.append((name, proc))
        return proc

    try:
        spawn("center", [
            args.center_bin, "--db-driver", "sqlite", "--db", db_path,
            "--host", "127.0.0.1", "--tcp-port", str(args.center_port),
            "--udp-port", "0", "--ws-port", "0"])
        spawn("rooms", [room_bin, "--config", cfg_path])
        ready = wait_for_log(work + "/rooms.log", "monitor-web http=", timeout=25)
        if not ready:
            print("room server did not become ready")
            print(open(work + "/rooms.log", encoding="utf-8", errors="replace").read()[-4000:])
            return 1

        primary_media = work + "/player-media/primary"
        replica_media = work + "/player-media/replica"
        spawn("primary", [
            player_bin,
            "--center-host", "127.0.0.1", "--center-port", str(args.center_port),
            "--account", "player-primary", "--password", "player-primary-secret",
            "--guid", "guid-primary-player", "--name", "PrimaryPlayer",
            "--media-root", primary_media, "--preview", "status-card",
            "--preview-fps", "2"])
        spawn("replica", [
            player_bin,
            "--center-host", "127.0.0.1", "--center-port", str(args.center_port),
            "--account", "player-replica-1", "--password", "player-replica-1-secret",
            "--guid", "guid-replica-1", "--name", "Replica1",
            "--media-root", replica_media, "--preview", "status-card",
            "--preview-all-players"])

        results = []

        def check(case, name, fn):
            try:
                ok, detail = fn()
            except Exception as exc:
                ok, detail = False, repr(exc)
            results.append((case, name, ok, detail))
            print("[%s] %-6s %s -> %s" % (
                "PASS" if ok else "FAIL", case, name,
                json.dumps(detail, ensure_ascii=False) if not isinstance(detail, str) else detail))
            return ok

        check("FM-01", "房间媒体目录与三类子目录", lambda: (
            all(os.path.isdir(work + "/data/media/" + folder)
                for folder in ("room-1-1002/音频", "room-1-1002/视频",
                               "room-1-1002/灯光", "room-1-1002/incoming",
                               "room-2-1003/音频", "room-2-1003/视频",
                               "room-2-1003/灯光", "room-2-1003/incoming")),
            "room-1-1002 and room-2-1003 layouts"))

        # Wait for primary + local replica to be reported online.
        room_api = "http://127.0.0.1:%d/api/players" % args.monitor_port
        online_ok, players = wait_for_http_json(
            room_api,
            lambda arr: any(
                p.get("groupId") == 1002 and
                {"guid-primary-player", "guid-local-replica-1002"}.issubset(
                    {m.get("guid") for m in p.get("members", [])})
                for p in arr),
            timeout=20)
        check("LR-01", "服务本地自动启动分播副本并上线", lambda: (
            online_ok and os.path.isfile(
                work + "/data/replica/room-1-1002/player.json"),
            "local replica config + online status"))

        os.makedirs(work + "/data/media/room-1-1002/视频", exist_ok=True)
        video_src = work + "/data/media/room-1-1002/视频/demo.bin"
        payload = (b"SHAREPANEL-AV-FILE-PUSH-TEST-" * 4096) + b"END"
        with open(video_src, "wb") as f:
            f.write(payload)
        src_sha = sha256_file(video_src)

        def fm_push():
            r = file_cmd(args.room_1002_control, 1002, "push", "视频",
                         "demo.bin", "guid-primary-player")
            dst = primary_media + "/视频/demo.bin"
            arrived = wait_for_file(dst, timeout=8.0, min_size=len(payload))
            return (r.get("ok") is True and arrived and
                    sha256_file(dst) == src_sha,
                    {"resp": r, "sha256": src_sha, "arrived": arrived})

        check("FM-02", "房间视频文件推送至主播并校验 SHA256", fm_push)

        os.makedirs(primary_media + "/音频", exist_ok=True)
        audio_src = primary_media + "/音频/audio.bin"
        audio_payload = b"SHAREPANEL-AV-FILE-PULL-TEST" * 2048
        with open(audio_src, "wb") as f:
            f.write(audio_payload)
        audio_sha = sha256_file(audio_src)

        def fm_pull():
            r = file_cmd(args.room_1002_control, 1002, "pull", "音频",
                         "audio.bin", "guid-primary-player")
            dst = work + "/data/media/room-1-1002/incoming/音频/audio.bin"
            arrived = wait_for_file(dst, timeout=8.0, min_size=len(audio_payload))
            return (r.get("ok") is True and arrived and
                    sha256_file(dst) == audio_sha,
                    {"resp": r, "sha256": audio_sha, "arrived": arrived})

        check("FM-03", "从主播拉取音频至房间 incoming 并校验", fm_pull)

        def fm_list_local():
            r = file_cmd(args.room_1002_control, 1002, "list-local", "视频", "")
            names = [e.get("path") for e in r.get("entries", [])]
            return (r.get("ok") is True and "demo.bin" in names, names)

        check("FM-04", "房间本地媒体列表", fm_list_local)

        def fm_security():
            bad_path = file_cmd(args.room_1002_control, 1002, "push", "视频",
                                "../../etc/passwd", "guid-primary-player")
            bad_cat = file_cmd(args.room_1002_control, 1002, "push", "secret",
                               "demo.bin", "guid-primary-player")
            cross_room = file_cmd(args.room_1003_control, 1003, "push", "视频",
                                  "demo.bin", "guid-primary-player")
            return (bad_path.get("ok") is False and
                    bad_cat.get("ok") is False and
                    cross_room.get("ok") is False,
                    {"traversal": bad_path.get("error"),
                     "category": bad_cat.get("error"),
                     "cross_room": cross_room.get("error")})

        check("FM-05", "路径穿越/非法类别/跨房间文件隔离", fm_security)

        def fm_remote_list():
            r = file_cmd(args.room_1002_control, 1002, "list", "音频",
                         "", "guid-primary-player")
            names = [e.get("path") for e in r.get("entries", [])]
            return (r.get("ok") is True and "audio.bin" in names, r)

        check("FM-06", "远端播放器目录列举", fm_remote_list)

        def fv_wall():
            status, ctype, body = http_get(
                "http://127.0.0.1:%d/" % args.monitor_port)
            text = body.decode("utf-8", errors="replace")
            return (status == 200 and "text/html" in ctype and
                    "SharePanel" in text and "/api/frame" in text,
                    "status=%d bytes=%d" % (status, len(body)))

        check("FV-01", "监控电视墙 HTML 网格页面", fv_wall)

        def fv_api_rooms():
            status, _, body = http_get(
                "http://127.0.0.1:%d/api/rooms" % args.monitor_port)
            rooms = json.loads(body.decode("utf-8"))
            groups = {r.get("groupId") for r in rooms}
            return (status == 200 and groups == {1002, 1003}, sorted(groups))

        check("FV-02", "电视墙 /api/rooms 房间清单", fv_api_rooms)

        def fv_frame():
            ok, _ = wait_for_http_json(
                "http://127.0.0.1:%d/api/frames" % args.monitor_port,
                lambda arr: any(m.get("guid") == "guid-primary-player"
                                for m in arr), timeout=12)
            status, ctype, body = http_get(
                "http://127.0.0.1:%d/api/frame?groupId=1002&guid=guid-primary-player"
                % args.monitor_port)
            return (ok and status == 200 and "image/jpeg" in ctype and
                    body.startswith(b"\xff\xd8\xff"),
                    "status=%d ctype=%s bytes=%d" % (status, ctype, len(body)))

        check("FV-03", "主播真实帧上报与 /api/frame JPEG", fv_frame)

        def fv_ws():
            with socket.create_connection(
                    ("127.0.0.1", args.monitor_ws_port), timeout=4) as sock:
                sock.settimeout(4)
                key = "dGhlIHNhbXBsZSBub25jZQ=="
                req = ("GET /ws/monitor HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                       "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n"
                       % key)
                sock.sendall(req.encode("utf-8"))
                resp = b""
                while b"\r\n\r\n" not in resp:
                    resp += sock.recv(4096)
                handshake_ok = b"101 Switching Protocols" in resp
                # Masked text frame "ping"
                payload = b"ping"
                mask = b"\x01\x02\x03\x04"
                masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
                sock.sendall(b"\x81" + bytes([0x80 | len(payload)]) + mask + masked)
                answer = sock.recv(4096)
                return (handshake_ok and b"pong" in answer,
                        "handshake=%d answer=%r" % (handshake_ok, answer[:16]))

        check("FV-04", "WebSocket /ws/monitor 握手与心跳", fv_ws)

        def fv_status_card():
            expected = {"guid-primary-player", "guid-local-replica-1002",
                        "guid-replica-1"}
            guids = set()
            for _ in range(20):
                _, _, body = http_get(
                    "http://127.0.0.1:%d/api/frames" % args.monitor_port)
                frames = json.loads(body.decode("utf-8"))
                guids = {f.get("guid") for f in frames
                         if f.get("groupId") == 1002}
                if expected.issubset(guids):
                    break
                time.sleep(0.3)
            sizes = {}
            for guid in sorted(expected):
                try:
                    status, ctype, data = http_get(
                        "http://127.0.0.1:{port}/api/frame?groupId=1002&guid={guid}"
                        .format(port=args.monitor_port, guid=guid))
                    sizes[guid] = (status, ctype, len(data))
                except Exception as exc:
                    sizes[guid] = repr(exc)
            ok = (expected.issubset(guids) and all(
                s == 200 and "image/jpeg" in c and n > 8000
                for s, c, n in sizes.values()))
            return (ok, {"frameGuids": sorted(guids), "jpegSizes": sizes})

        check("FV-05", "全房间在线播放器状态卡画面与文字", fv_status_card)

        def fm_web_api():
            status, resp = http_post(
                "http://127.0.0.1:%d/api/file-command" % args.monitor_port,
                {"kind": "file.command", "groupId": 1002, "op": "list-local",
                 "category": "视频", "path": ""})
            names = [e.get("path") for e in resp.get("entries", [])]
            return (status == 200 and resp.get("ok") is True and
                    "demo.bin" in names, resp)

        check("FM-07", "电视墙 /api/file-command 文件列表", fm_web_api)

        def lr_status():
            r = control_line(args.room_1002_control, {
                "kind": "player.status.query", "schemaVersion": 1,
                "groupId": 1002, "roomId": 1, "guid": ""})
            guids = {m.get("guid") for m in r.get("members", [])}
            return ("guid-local-replica-1002" in guids and
                    "guid-primary-player" in guids, sorted(guids))

        check("LR-02", "本地分播副本出现在房间状态视图", lr_status)

        def lr_log():
            log = open(work + "/data/replica/room-1-1002/replica.log",
                       encoding="utf-8", errors="replace").read()
            return ("guid=guid-local-replica-1002" in log and
                    "ready=1" in log, log[-240:].replace("\n", " | "))

        check("LR-03", "本地分播副本独立日志与上线记录", lr_log)

        def rl_limits():
            _, _, rooms_body = http_get(
                "http://127.0.0.1:%d/api/rooms" % args.monitor_port)
            rooms = json.loads(rooms_body.decode("utf-8"))
            _, _, players_body = http_get(
                "http://127.0.0.1:%d/api/players" % args.monitor_port)
            players = json.loads(players_body.decode("utf-8"))
            room1002 = next((r for r in rooms if r.get("groupId") == 1002), {})
            view1002 = next((p for p in players if p.get("groupId") == 1002), {})
            return (
                room1002.get("maxRooms") == 8 and
                room1002.get("maxReplicasPerRoom") == 2 and
                room1002.get("replicaCount") == 2 and
                view1002.get("maxReplicas") == 2 and
                view1002.get("replicaCount") == 2,
                {"maxRooms": room1002.get("maxRooms"),
                 "maxReplicasPerRoom": room1002.get("maxReplicasPerRoom"),
                 "replicaCount": room1002.get("replicaCount")})

        check("RL-01", "配置文件限额与电视墙状态视图一致", rl_limits)

        spawn("replica3", [
            player_bin,
            "--center-host", "127.0.0.1", "--center-port", str(args.center_port),
            "--account", "player-replica-3", "--password", "player-replica-1-secret",
            "--guid", "guid-replica-3", "--name", "Replica3",
            "--media-root", work + "/player-media/replica3", "--preview", "none"])
        rejected = wait_for_log(
            work + "/rooms.log", "STATUS_REJECTED guid=guid-replica-3", timeout=15)
        rooms_log = open(work + "/rooms.log",
                         encoding="utf-8", errors="replace").read()

        def rl_third_replica():
            r = control_line(args.room_1002_control, {
                "kind": "player.status.query", "schemaVersion": 1,
                "groupId": 1002, "roomId": 1, "guid": ""})
            guids = {m.get("guid") for m in r.get("members", [])}
            return (rejected and "replica limit reached (max=2)" in rooms_log and
                    "guid-replica-3" not in guids and r.get("replicaCount") == 2,
                    {"rejected": rejected, "members": sorted(guids),
                     "replicaCount": r.get("replicaCount"),
                     "maxReplicas": r.get("maxReplicas")})

        check("RL-02", "第 3 个独立分播端按配置上限被拒绝", rl_third_replica)

        def ui_web_page():
            status, ctype, body = http_get(
                "http://127.0.0.1:%d/" % args.monitor_port)
            html = body.decode("utf-8", errors="replace")
            markers = ("素材库", "监控电视墙", "播放器连接",
                       "/api/command", "/api/upload",
                       "全部播放", "全部停止", "全部静音")
            missing = [m for m in markers if m not in html]
            # 统一日志规则：服务器 Web 不展示日志，日志由日志服务器集中管理
            no_logs = ("全部运行日志" not in html and "/api/logs" not in html)
            return (status == 200 and "text/html" in ctype and
                    not missing and no_logs,
                    {"status": status, "bytes": len(body),
                     "missing": missing, "noLogs": no_logs})

        check("UI-01", "Web 管理平台页面布局与接口", ui_web_page)

        def ui_command():
            status, resp = http_post(
                "http://127.0.0.1:%d/api/command" % args.monitor_port,
                {"groupId": 1002, "cardId": "av.cmd.volume",
                 "action": "volume", "params": {"value": 66}})
            members = []
            for _ in range(20):
                _, _, players_body = http_get(
                    "http://127.0.0.1:%d/api/players" % args.monitor_port)
                view = next((p for p in json.loads(players_body.decode("utf-8"))
                             if p.get("groupId") == 1002), {})
                members = view.get("members", [])
                if (len(members) == 3 and
                        all(m.get("avValue") == 66 for m in members)):
                    break
                time.sleep(0.3)
            return (status == 200 and resp.get("ok") is True and
                    all(m.get("avValue") == 66 for m in members) and
                    len(members) == 3,
                    {"ack": resp, "avValues": [m.get("avValue") for m in members]})

        check("UI-02", "Web 页面控制命令下发到全房间播放器", ui_command)

        def ui_logs():
            try:
                status, _, _ = http_get(
                    "http://127.0.0.1:%d/api/logs?limit=200" % args.monitor_port)
            except urllib.error.HTTPError as exc:
                status = exc.code
            return (status == 404,
                    {"status": status, "logsEndpointDisabled": status == 404})

        check("UI-03", "服务器 Web 不提供日志查询（统一提交日志服务器）", ui_logs)

        def ui_upload():
            raw = b"UI-UPLOAD-CONTENT-" + bytes(range(64))
            url = ("http://127.0.0.1:{port}/api/upload?groupId=1002"
                   "&category=%E8%A7%86%E9%A2%91&path=ui-upload.bin"
                   ).format(port=args.monitor_port)
            req = urllib.request.Request(
                url, data=raw, headers={"Content-Type": "application/octet-stream"},
                method="POST")
            with urllib.request.urlopen(req, timeout=8) as response:
                resp = json.loads(response.read().decode("utf-8"))
            _, _, files_body = http_get(
                "http://127.0.0.1:{port}/api/files?groupId=1002"
                "&category=%E8%A7%86%E9%A2%91".format(port=args.monitor_port))
            names = [e.get("path") for e in json.loads(files_body.decode("utf-8"))]
            return (resp.get("ok") is True and "ui-upload.bin" in names,
                    {"resp": resp, "files": names})

        check("UI-04", "Web 素材上传写入房间视频目录", ui_upload)

        ui_bin = args.bin_dir + "/player-management-ui" + exe
        env = os.environ.copy()
        if os.name != "nt":
            env["QT_QPA_PLATFORM"] = "offscreen"
        proc = subprocess.run(
            [ui_bin, "--host", "127.0.0.1", "--port", str(args.monitor_port),
             "--web-port", "0", "--self-test-ms", "2500"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20, env=env)
        ui_out = proc.stdout.decode("utf-8", errors="replace")

        def ui_widgets():
            line = next((l for l in ui_out.splitlines()
                         if l.startswith("UI_READY")), "")
            parts = dict(
                (kv.split("=", 1) for kv in line.split()[1:] if "=" in kv))
            ok = (proc.returncode == 0 and line.startswith("UI_READY") and
                  int(parts.get("requests", "0")) >= 3 and
                  int(parts.get("rooms", "0")) >= 2)
            return (ok, {"returncode": proc.returncode,
                         "line": line or ui_out[-300:]})

        check("UI-05", "Qt Widgets 桌面 UI 与 Web 同时可用", ui_widgets)

        def ui_ws_port():
            _, _, body = http_get("http://127.0.0.1:%d/" % args.monitor_port)
            html = body.decode("utf-8", errors="replace")
            marker = "location.hostname+':'+%d+'/ws/monitor'" % args.monitor_ws_port
            handshake_ok = False
            if marker in html:
                with socket.create_connection(
                        ("127.0.0.1", args.monitor_ws_port), timeout=4) as sock:
                    sock.settimeout(4)
                    key = "dGhlIHNhbXBsZSBub25jZQ=="
                    req = ("GET /ws/monitor HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                           "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                           "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n"
                           % key)
                    sock.sendall(req.encode("utf-8"))
                    resp = b""
                    while b"\r\n\r\n" not in resp:
                        resp += sock.recv(4096)
                    handshake_ok = b"101 Switching Protocols" in resp
            return (marker in html and handshake_ok,
                    {"port": args.monitor_ws_port,
                     "marker": marker in html, "handshake": handshake_ok})

        check("UI-06", "Web 页面 WebSocket 端口与监听一致", ui_ws_port)

        ui_web_port = args.monitor_port + 10
        ui_web_ws_port = ui_web_port + 1
        ui_web_proc = subprocess.Popen(
            [ui_bin, "--host", "127.0.0.1", "--port", str(args.monitor_port),
             "--web-port", str(ui_web_port), "--web-ws-port", str(ui_web_ws_port),
             "--self-test-ms", "15000"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
        time.sleep(1.2)

        def ui_embedded_web():
            detail = {"running": ui_web_proc.poll() is None}
            try:
                status, ctype, body = 0, "", b""
                for _ in range(8):
                    try:
                        status, ctype, body = http_get(
                            "http://127.0.0.1:%d/" % ui_web_port)
                        if status == 200:
                            break
                    except urllib.error.HTTPError as exc:
                        status = exc.code
                        detail["lastError"] = exc.read().decode("utf-8", errors="replace")[:200]
                    time.sleep(0.4)
                html = body.decode("utf-8", errors="replace")
                markers = ("素材库", "监控电视墙", "播放器连接",
                           "/api/command", "/api/upload")
                no_logs = ("全部运行日志" not in html and "/api/logs" not in html)
                try:
                    logs_status, _, _ = http_get(
                        "http://127.0.0.1:%d/api/logs" % ui_web_port)
                except urllib.error.HTTPError as exc:
                    logs_status = exc.code
                ws_marker = "location.hostname+':'+%d+'/ws/monitor'" % ui_web_ws_port
                _, _, rooms_body = http_get(
                    "http://127.0.0.1:%d/api/rooms" % ui_web_port)
                proxied_rooms = [r.get("groupId") for r in json.loads(
                    rooms_body.decode("utf-8"))]
                _, _, upstream_rooms_body = http_get(
                    "http://127.0.0.1:%d/api/rooms" % args.monitor_port)
                upstream_rooms = [r.get("groupId") for r in json.loads(
                    upstream_rooms_body.decode("utf-8"))]
                ws_ok = False
                if ws_marker in html:
                    with socket.create_connection(
                            ("127.0.0.1", ui_web_ws_port), timeout=4) as sock:
                        sock.settimeout(4)
                        key = "dGhlIHNhbXBsZSBub25jZQ=="
                        req = ("GET /ws/monitor HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                               "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                               "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n"
                               % key)
                        sock.sendall(req.encode("utf-8"))
                        resp = b""
                        while b"\r\n\r\n" not in resp:
                            resp += sock.recv(4096)
                        ws_ok = b"101 Switching Protocols" in resp
                ok = (detail["running"] and status == 200 and
                      "text/html" in ctype and
                      all(m in html for m in markers) and no_logs and
                      logs_status == 404 and ws_marker in html and
                      ws_ok and proxied_rooms == upstream_rooms)
                detail.update({"htmlBytes": len(body), "rooms": proxied_rooms,
                               "ws": ws_ok, "wsMarker": ws_marker in html,
                               "noLogs": no_logs, "logsStatus": logs_status})
                return (ok, detail)
            except Exception as exc:
                detail["error"] = repr(exc)
                return (False, detail)

        check("UI-07", "player-management-ui 同时启动内嵌 Web 与桌面界面", ui_embedded_web)
        if ui_web_proc.poll() is None:
            ui_web_proc.terminate()
        try:
            ui_web_out, _ = ui_web_proc.communicate(timeout=8)
        except subprocess.TimeoutExpired:
            ui_web_proc.kill()
            ui_web_out, _ = ui_web_proc.communicate()
        if "[player-ui] web=http://127.0.0.1:%d/" % ui_web_port not in ui_web_out.decode(
                "utf-8", errors="replace"):
            results[-1] = ("UI-07", results[-1][1], False,
                           "missing embedded web startup line: " +
                           ui_web_out.decode("utf-8", errors="replace")[-300:])
            print("[FAIL] UI-07 embedded web startup line missing")

    finally:
        for name, proc in reversed(procs):
            if proc.poll() is None:
                if os.name == "nt":
                    proc.terminate()
                else:
                    proc.send_signal(signal.SIGTERM)
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
        for log in logs:
            log.close()
        # On Windows, terminating the room server does not terminate its
        # QProcess child (the local replica); clean up test-owned children.
        try:
            import psutil
            work_norm = work.replace("\\", "/").lower()
            for proc_info in psutil.process_iter(["pid", "cmdline", "name"]):
                name = (proc_info.info.get("name") or "").lower()
                cmd = " ".join(proc_info.info.get("cmdline") or []).replace("\\", "/").lower()
                if "sharepanel-player" in name and work_norm in cmd:
                    try:
                        psutil.Process(proc_info.info["pid"]).kill()
                    except Exception:
                        pass
        except ImportError:
            pass

    failed = [r for r in results if not r[2]]
    summary = "AV_MANAGEMENT_E2E: %d total, %d PASS, %d FAIL" % (
        len(results), len(results) - len(failed), len(failed))
    print(summary)
    if args.report:
        with open(args.report, "w", encoding="utf-8") as f:
            f.write("# 音视频管理服务器升级实启测试记录\n\n")
            f.write("- 执行方式：`python3 tests/e2e/av_management_e2e.py`（独立 SQLite 库与 29700-29714 端口）\n")
            f.write("- %s\n\n" % summary)
            f.write("| 用例 | 测试项 | 结果 | 证据 |\n|---|---|---|---|\n")
            for case, name, ok, detail in results:
                f.write("| %s | %s | %s | `%s` |\n" % (
                    case, name, "PASS" if ok else "FAIL",
                    json.dumps(detail, ensure_ascii=False)
                    if not isinstance(detail, str) else detail))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
