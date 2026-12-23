#!/usr/bin/env python3
"""Isolated multi-room / status-isolation E2E for sharepanel-player-group-server.

Runs on the Linux server (192.168.1.13) with a temporary SQLite copy of the
directory database on unused ports; never touches the production PostgreSQL
database or the running systemd services.

Covers RM-03/RM-04/RM-05, PS-08 and RG-01 (16 AV cards in two rooms).
"""
import argparse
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

MAGIC = b"SPGROUP1\n"

CARDS = (
    ("av.cmd.loadfile", "load_media", {"materialId": "av-material-1", "value": 1}),
    ("av.cmd.seek", "seek", {"positionUs": 30, "value": 30}),
    ("av.cmd.play", "play", {"value": 1}),
    ("av.cmd.pause", "pause", {"value": 0}),
    ("av.cmd.prevnext", "prevnext", {"value": 1}),
    ("av.cmd.mute", "mute", {"value": 0}),
    ("av.cmd.secondary", "secondary_output", {"value": 1}),
    ("av.cmd.fadein", "fade_in", {"value": 1}),
    ("av.cmd.fadeout", "fade_out", {"value": 0}),
    ("av.cmd.midi", "midi", {"value": 1}),
    ("av.cmd.timecode", "timecode", {"value": 1}),
    ("av.cmd.fullscreen", "fullscreen", {"value": 1}),
    ("av.cmd.snapshot", "snapshot", {"value": 1}),
    ("av.cmd.volume", "volume", {"value": 66}),
    ("av.cmd.speed", "rate", {"rate": 2.0, "value": 20}),
    ("av.cmd.listmode", "list_mode", {"value": 3}),
)


def parse_args():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default="/home/xong/SHarePanelPlayerGroupServer")
    ap.add_argument("--center-bin",
                    default="/home/xong/SHarePanelServer/build-linux/apps/sharepanel-node/sharepanel-node")
    ap.add_argument("--src-db", default="/home/xong/SHarePanelServer/sharepanel_groups.sqlite3")
    ap.add_argument("--work-dir", default="/tmp/spgs-multiroom-e2e")
    ap.add_argument("--center-port", type=int, default=29600)
    ap.add_argument("--room-1002-client", type=int, default=29604)
    ap.add_argument("--room-1002-control", type=int, default=29602)
    ap.add_argument("--room-1003-client", type=int, default=29614)
    ap.add_argument("--room-1003-control", type=int, default=29612)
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


def control_line(port, obj, timeout=4.0):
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


def make_command(seq, group_id, primary_guid, card, action, params):
    return {
        "kind": "player.command",
        "schemaVersion": 1,
        "seq": seq,
        "deviceAddress": "%d/%s" % (group_id, primary_guid),
        "groupId": group_id,
        "cardId": card,
        "action": action,
        "scope": "all",
        "params": dict(params, unitId=group_id - 1000),
        "issuedAtUs": 0,
    }


def status_query(group_id, room_id):
    return {
        "kind": "player.status.query",
        "schemaVersion": 1,
        "groupId": group_id,
        "roomId": room_id,
        "guid": "",
    }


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
        account, guid, display, salt, pw_hash, iters, enabled, created, ptype, role, role_id = row
        conn.execute(
            "INSERT OR REPLACE INTO client_accounts "
            "(account,guid,group_id,display_name,password_salt,password_hash,"
            "iterations,enabled,created_us,program_type_id,group_role,role_id) "
            "VALUES (?,?,1003,?,?,?,?,?,?,?,?,?)",
            (account + "-1003", guid + "-1003", display + "-1003", salt, pw_hash,
             iters, enabled, created, ptype, role, role_id),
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
    room_cfg_path = work + "/rooms.json"
    with open(room_cfg_path, "w", encoding="utf-8") as f:
        json.dump(room_cfg, f, indent=2)

    center_log = open(work + "/center.log", "wb")
    room_log = open(work + "/rooms.log", "wb")
    center = subprocess.Popen(
        [args.center_bin, "--db-driver", "sqlite", "--db", db_path,
         "--host", "127.0.0.1", "--tcp-port", str(args.center_port),
         "--udp-port", "0", "--ws-port", "0"],
        stdout=center_log, stderr=subprocess.STDOUT, cwd=work, start_new_session=True)
    room = subprocess.Popen(
        [args.root + "/build-linux/sharepanel-player-group-server",
         "--config", room_cfg_path],
        stdout=room_log, stderr=subprocess.STDOUT, cwd=work, start_new_session=True)

    results = []
    try:
        def check(case, name, fn):
            try:
                ok, detail = fn()
            except Exception as exc:
                ok, detail = False, repr(exc)
            results.append((case, name, ok, detail))
            print("[%s] %-6s %s -> %s" % ("PASS" if ok else "FAIL", case, name, detail))
            return ok

        ready = wait_for_log(work + "/rooms.log", "rooms=2", timeout=25)
        check("RM-04", "双房间单进程启动与双上联", lambda: (
            ready and "uplink=1" in open(work + "/rooms.log", encoding="utf-8", errors="replace").read(),
            open(work + "/rooms.log", encoding="utf-8", errors="replace").read().splitlines()[-1] if ready else "no READY",
        ))

        def auth_1002():
            r = frame(args.center_port, {
                "kind": "group.auth.req", "requestId": 201,
                "account": "player-gs-mgmt", "password": "player-gs-secret",
                "guid": "guid-player-gs-mgmt", "name": "room-1002"})
            return (r.get("ok") is True and r.get("groupId") == 1002 and
                    r.get("groupServerPort") == args.room_1002_client, r)
        check("RM-04a", "上层识别 1002 提升上联", auth_1002)

        def auth_1003():
            r = frame(args.center_port, {
                "kind": "group.auth.req", "requestId": 202,
                "account": "player-gs-mgmt-1003", "password": "player-gs-secret",
                "guid": "guid-player-gs-mgmt-1003", "name": "room-1003"})
            return (r.get("ok") is True and r.get("groupId") == 1003 and
                    r.get("groupServerPort") == args.room_1003_client, r)
        check("RM-04b", "上层识别 1003 提升上联", auth_1003)

        def room_isolation():
            a = control_line(args.room_1002_control,
                             make_command(9101, 1002, "guid-primary-player",
                                          "av.cmd.play", "play", {"value": 1}))
            b = control_line(args.room_1003_control,
                             make_command(9102, 1003, "guid-primary-player-1003",
                                          "av.cmd.play", "play", {"value": 1}))
            c = control_line(args.room_1003_control,
                             make_command(9103, 1002, "guid-primary-player",
                                          "av.cmd.play", "play", {"value": 1}))
            d = control_line(args.room_1002_control,
                             make_command(9104, 1003, "guid-primary-player-1003",
                                          "av.cmd.play", "play", {"value": 1}))
            return (a.get("ok") is True and a.get("groupId") == 1002 and
                    b.get("ok") is True and b.get("groupId") == 1003 and
                    c.get("ok") is False and d.get("ok") is False,
                    {"1002_ok": a.get("ok"), "1003_ok": b.get("ok"),
                     "cross_1003": c.get("error"), "cross_1002": d.get("error")})
        check("RM-03", "房间端口与跨组控制隔离", room_isolation)

        def status_view_isolation():
            v2 = control_line(args.room_1002_control, status_query(1002, 1))
            v3 = control_line(args.room_1003_control, status_query(1003, 2))
            return (v2.get("kind") == "player.status.view" and v2.get("groupId") == 1002 and
                    v2.get("roomId") == 1 and v2.get("primaryGuid") == "guid-primary-player" and
                    v3.get("kind") == "player.status.view" and v3.get("groupId") == 1003 and
                    v3.get("roomId") == 2 and v3.get("primaryGuid") == "guid-primary-player-1003",
                    {"1002": (v2.get("groupId"), v2.get("roomId"), v2.get("primaryGuid")),
                     "1003": (v3.get("groupId"), v3.get("roomId"), v3.get("primaryGuid"))})
        check("PS-08", "跨房间状态查询隔离", status_view_isolation)

        def all_cards_two_rooms():
            bad = []
            for idx, (card, action, params) in enumerate(CARDS):
                r2 = control_line(args.room_1002_control,
                                  make_command(9200 + idx, 1002, "guid-primary-player",
                                               card, action, params))
                r3 = control_line(args.room_1003_control,
                                  make_command(9300 + idx, 1003, "guid-primary-player-1003",
                                               card, action, params))
                if not (r2.get("ok") and r2.get("cardId") == card):
                    bad.append(("1002", card, r2.get("error")))
                if not (r3.get("ok") and r3.get("cardId") == card):
                    bad.append(("1003", card, r3.get("error")))
            return (not bad, "32/32 ok" if not bad else bad[:4])
        check("RG-01", "双房间 16 张 AV 卡片全量仲裁", all_cards_two_rooms)

        # RM-05: graceful shutdown with offline notices for both rooms.
        room.send_signal(signal.SIGTERM)
        try:
            exit_code = room.wait(timeout=10)
        except subprocess.TimeoutExpired:
            exit_code = -9
            room.kill()
        log_text = open(work + "/rooms.log", encoding="utf-8", errors="replace").read()
        notices = log_text.count("offline notice answered ok=1")
        check("RM-05", "逆序优雅退出与上层摘除",
              lambda: (exit_code == 75 and notices == 2,
                       "exit=%d offline-notices=%d" % (exit_code, notices)))
    finally:
        for proc in (room, center):
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
        room_log.close()
        center_log.close()

    failed = [r for r in results if not r[2]]
    summary = "MULTIROOM_E2E: %d total, %d PASS, %d FAIL" % (
        len(results), len(results) - len(failed), len(failed))
    print(summary)
    if args.report:
        with open(args.report, "w", encoding="utf-8") as f:
            f.write("# 多房间管理器实启测试记录\n\n")
            f.write("- 执行方式：`python3 tests/e2e/multiroom_e2e.py`（独立 SQLite 库与 29600/29602/29604/29612/29614 端口，不触碰生产 PostgreSQL 与 systemd 服务）\n")
            f.write("- %s\n\n" % summary)
            f.write("| 用例 | 测试项 | 结果 | 证据 |\n|---|---|---|---|\n")
            for case, name, ok, detail in results:
                f.write("| %s | %s | %s | `%s` |\n" % (
                    case, name, "PASS" if ok else "FAIL",
                    json.dumps(detail, ensure_ascii=False) if not isinstance(detail, str) else detail))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
