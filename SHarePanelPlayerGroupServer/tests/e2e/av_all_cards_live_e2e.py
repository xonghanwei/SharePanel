#!/usr/bin/env python3
"""全量 16 张 AV 事件卡片 × 10 轮 + 修改设备地址 × 10 轮五进程实启验证。

拓扑：sharepanel-node（上层服务器）+ lightshow-server（控制中心）+ 播放器分组服务器
      + 1 主播放器 + 2 同步分播。

第一轮（phase A）：设备地址 1002/guid-primary-player，卡片从机地址 unitId=2；
第二轮（phase B）：修改地址为 1003/guid-primary-player-1003，卡片从机地址 unitId=3，
                  并额外验证旧 unitId=2 被拒绝。

每轮执行 /api/control stop → start，触发全部 16 张卡片，逐条核对：
  - LightShowServer 下发 16 条；
  - 分组服务器仲裁 ok=1 且汇总 3 份 ack；
  - 主播放器与 2 个分播收到一致的 card/action/unit/avEvent/avValue/epoch/playback/rev/startAt。
不修改生产数据库；所有进程、数据库与配置都在 build/live-test/ 下隔离。
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import socket
import sqlite3
import struct
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

ROOT = Path("D:/CodeBudd/SHarePanelPlayerGroupServer")
LIVE = ROOT / "build" / "live-test"
NODE_EXE = Path("D:/CodeBudd/SHarePanelServer/dist/g2/bin/sharepanel-node.exe")
LS_EXE = Path("D:/CodeBudd/SHarePanelLightShowServer/build/app/lightshow-server.exe")
GS_EXE = ROOT / "build" / "sharepanel-player-group-server.exe"
PLAYER_EXE = ROOT / "build" / "sharepanel-player.exe"
QT_BIN = Path("C:/Qt/6.12.0/mingw_64/bin")

CENTER_PORT = 19562
WEB_PORT = 18080
EVENT_STEP_MS = 120

# (event, typeId, action, 合法寄存器取值)
CARDS = (
    (1,  "av.cmd.loadfile",  "load_media",       1),
    (2,  "av.cmd.seek",      "seek",             30),
    (3,  "av.cmd.play",      "play",             1),
    (4,  "av.cmd.pause",     "pause",            0),
    (5,  "av.cmd.prevnext",  "prevnext",         1),
    (6,  "av.cmd.mute",      "mute",             0),
    (7,  "av.cmd.secondary", "secondary_output", 1),
    (8,  "av.cmd.fadein",    "fade_in",          1),
    (9,  "av.cmd.fadeout",   "fade_out",         0),
    (10, "av.cmd.midi",      "midi",             1),
    (11, "av.cmd.timecode",  "timecode",         1),
    (12, "av.cmd.fullscreen","fullscreen",       1),
    (13, "av.cmd.snapshot",  "snapshot",         1),
    (14, "av.cmd.volume",    "volume",           66),
    (15, "av.cmd.speed",     "rate",             20),
    (16, "av.cmd.listmode",  "list_mode",        3),
)

PHASES = {
    "A": {
        "groupId": 1002,
        "destination": "guid-player-gs-mgmt",
        "deviceAddress": "1002/guid-primary-player",
        "unitId": 2,
        "mgmtAccount": "player-gs-mgmt",
        "mgmtGuid": "guid-player-gs-mgmt",
        "mgmtPassword": "player-gs-secret",
        "players": (
            ("player-primary", "guid-primary-player", "player-primary-secret"),
            ("player-replica-1", "guid-replica-1", "player-replica-1-secret"),
            ("player-replica-2", "guid-replica-2", "player-replica-2-secret"),
        ),
        "clientPort": 19122,
        "controlPort": 19201,
        "dataRoot": LIVE / "data-av-all" / "g1002",
    },
    "B": {
        "groupId": 1003,
        "destination": "guid-player-gs-mgmt-1003",
        "deviceAddress": "1003/guid-primary-player-1003",
        "unitId": 3,
        "mgmtAccount": "player-gs-mgmt-1003",
        "mgmtGuid": "guid-player-gs-mgmt-1003",
        "mgmtPassword": "player-gs-secret-1003",
        "players": (
            ("player-primary-1003", "guid-primary-player-1003", "player-primary-secret-1003"),
            ("player-replica-1-1003", "guid-replica-1-1003", "player-replica-1-secret-1003"),
            ("player-replica-2-1003", "guid-replica-2-1003", "player-replica-2-secret-1003"),
        ),
        "clientPort": 19132,
        "controlPort": 19211,
        "dataRoot": LIVE / "data-av-all" / "g1003",
    },
}


def log(msg):
    print("[av-all-cards] " + msg, flush=True)


def derive(password, salt, iterations=20000):
    digest = hashlib.sha256(salt + password.encode()).digest()
    for _ in range(iterations - 1):
        digest = hashlib.sha256(digest).digest()
    return digest


def wait_port(port, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.3):
                return True
        except OSError:
            time.sleep(0.1)
    return False


def kill_processes():
    for name in ("lightshow-server.exe", "sharepanel-player.exe",
                 "sharepanel-player-group-server.exe", "sharepanel-node.exe"):
        subprocess.run(["taskkill", "//F", "//IM", name],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def start_process(cmd, log_path, env, cwd=None):
    log_path.parent.mkdir(parents=True, exist_ok=True)
    f = open(log_path, "wb")
    proc = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT,
                            env=env, cwd=str(cwd or LIVE))
    return proc, f


def stop_process(proc, f):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=4)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=3)
    f.close()


def read_new(path, offset):
    with open(path, "rb") as f:
        f.seek(offset)
        return f.read().decode("utf-8", errors="replace"), f.tell()


def file_size(path):
    return path.stat().st_size if path.exists() else 0


def load_project(path):
    raw = path.read_bytes()
    if raw.startswith(b"LSPROJ01"):
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        key = hashlib.sha256(b"LightShow.Project.File.Key.v1").digest()
        iv = raw[8:24]
        plain_len = int.from_bytes(raw[24:28], "big")
        cipher = raw[44:]
        plain = Cipher(algorithms.AES(key), modes.CBC(iv)).decryptor().update(cipher)[:plain_len]
        return json.loads(plain.decode("utf-8"))
    return json.loads(raw.decode("utf-8"))


def prepare_db(dst):
    """基于已有 1002 测试库复制一份，补充 1003 分组与账号。"""
    src = LIVE / "test_groups.sqlite3"
    shutil.copy2(src, dst)
    conn = sqlite3.connect(dst)
    now = int(time.time() * 1_000_000)
    base = conn.execute("SELECT password_salt, password_hash, iterations FROM groups WHERE group_id=1001").fetchone()
    if base is None:
        raise RuntimeError("source DB missing group 1001")

    phase_b = PHASES["B"]
    gid = phase_b["groupId"]
    for table in ("group_servers", "client_accounts", "roles", "groups"):
        conn.execute("DELETE FROM %s WHERE group_id=?" % table, (gid,))
    conn.execute("INSERT INTO groups VALUES (?,?,?,?,?,?,?,?,?)",
                 ("player-gs-admin-1003", gid, "PlayerGroupServer1003",
                  base[0], base[1], base[2], now, 1, 0))
    for role_id, name in ((1, "default"), (2, "管理端"), (3, "终端")):
        conn.execute("INSERT INTO roles VALUES (?,?,?,?)", (gid, role_id, name, now))

    def add_account(account, guid, password, role_id, group_role=0):
        salt = hashlib.sha256((account + "-salt").encode()).digest()[:8]
        conn.execute("INSERT INTO client_accounts VALUES (?,?,?,?,?,?,?,?,?,?,?,?)",
                     (account, guid, gid, account, salt, derive(password, salt),
                      20000, 1, now, 0, group_role, role_id))

    add_account(phase_b["mgmtAccount"], phase_b["mgmtGuid"], phase_b["mgmtPassword"], 2)
    add_account("player-gs-term-1003", "guid-player-gs-term-1003",
                "player-gs-term-secret-1003", 3)
    for i, (account, guid, password) in enumerate(phase_b["players"]):
        add_account(account, guid, password, 3, group_role=1 if i == 0 else 0)
    conn.execute("INSERT INTO group_servers VALUES (?,?,?,?,?)",
                 (gid, phase_b["mgmtAccount"], phase_b["mgmtGuid"], 1, now))
    conn.commit()
    if conn.execute("PRAGMA foreign_key_check").fetchall():
        raise RuntimeError("foreign key check failed")
    conn.close()


def write_configs(cfg_dir, db):
    cfg_dir.mkdir(parents=True, exist_ok=True)
    paths = {}
    for name, ph in PHASES.items():
        gs_cfg = {
            "groupId": ph["groupId"],
            "groupIdBase": 1000,
            "clientPort": ph["clientPort"],
            "controlPort": ph["controlPort"],
            "expectedPlayers": 3,
            "dispatchToken": "player-gs-token",
            "db": str(db),
            "dataRoot": str(ph["dataRoot"]),
            "centerHost": "127.0.0.1",
            "centerPort": CENTER_PORT,
            "account": ph["mgmtAccount"],
            "password": ph["mgmtPassword"],
            "guid": ph["mgmtGuid"],
            "centerClientHost": "127.0.0.1",
            "watchdogTimeoutMs": 30000,
        }
        gs_path = cfg_dir / ("gs-%d.json" % ph["groupId"])
        gs_path.write_text(json.dumps(gs_cfg, ensure_ascii=False, indent=2), encoding="utf-8")
        player_paths = []
        for account, guid, password in ph["players"]:
            p_cfg = {
                "centerHost": "127.0.0.1",
                "centerPort": CENTER_PORT,
                "account": account,
                "password": password,
                "guid": guid,
                "name": guid,
                "groupIdBase": 1000,
            }
            p_path = cfg_dir / ("player-%s.json" % guid)
            p_path.write_text(json.dumps(p_cfg, ensure_ascii=False, indent=2), encoding="utf-8")
            player_paths.append(p_path)
        paths[name] = (gs_path, player_paths)
    settings_b = cfg_dir / "show-settings-1003.json"
    settings_b.write_text(json.dumps({
        "schema": "lightshow-settings",
        "sharePanel": {
            "enabled": True,
            "host": "127.0.0.1",
            "port": CENTER_PORT,
            "account": "player-gs-term-1003",
            "password": "player-gs-term-secret-1003",
            "guid": "guid-player-gs-term-1003",
            "name": "LightShowControl1003",
        },
    }, ensure_ascii=False, indent=2), encoding="utf-8")
    return paths


def build_project(template, phase, path):
    obj = json.loads(json.dumps(template))
    unit = phase["unitId"]
    gw = obj["gateways"][0]
    gw["destination"] = phase["destination"]
    gw["deviceAddress"] = phase["deviceAddress"]
    gw["io"]["slaveId"] = unit
    gw["io"]["points"] = [
        {
            "address": event, "bitIndex": 0, "category": "av",
            "dataType": "u16", "deadband": 0, "decimals": -1,
            "kind": "AO", "name": "av.cmd.a%02d" % event,
            "offset": 0, "scale": 1, "wordOrder": "ABCD", "writable": True,
        }
        for event, _, _, _ in CARDS
    ]

    events = []
    for idx, (event, type_id, _, value) in enumerate(CARDS):
        event_id = "e-av-%02d" % event
        params = {
            "address": event, "count": 1, "frameLength": "0006",
            "function": 16, "length": 2, "protocolId": "0000",
            "slave": unit, "transactionId": "自动递增",
            "transport": "Modbus TCP", "value": value,
        }
        output_hex = "00 01 00 00 00 09 %02X 10 00 %02X 00 01 01 00 %02X" % (unit, event, value)
        events.append({
            "color": "#4a90e2",
            "enabled": True,
            "id": event_id,
            "name": type_id,
            "payload": {
                "action": "Write",
                "attributes": {
                    "method": "writeMultipleRegisters",
                    "methodSlot": 1,
                    "params": dict(params),
                },
                "method": "writeMultipleRegisters",
                "methodSlot": 1,
                "outputHex": output_hex,
                "params": params,
                "targetPoint": "av.cmd.a%02d" % event,
            },
            "timeMs": idx * EVENT_STEP_MS,
            "triggerable": True,
            "type": type_id,
            "ui": {
                "background": "#ffffff", "borderColor": "#9e9e9e", "borderWidthPx": 1,
                "color": "#4a90e2", "custom": {}, "elementType": "event",
                "fontSize": 12, "heightPx": 44, "icon": "", "id": event_id,
                "name": type_id, "opacity": 1, "radiusPx": 4, "shape": "rounded",
                "textColor": "#222222", "toolTip": "", "typeId": type_id,
                "visible": True, "widthPx": 150, "xPx": 0, "yPx": 0, "zOrder": 0,
            },
        })
    queue = obj["queues"][0]
    queue["events"] = events
    queue["loop"] = False
    obj["project"]["configFile"] = str(path)
    obj["project"]["name"] = "AV 16 卡全量 - %s" % phase["deviceAddress"]
    obj["project"]["durationMs"] = 10000
    obj["timeline"]["durationMs"] = 10000
    path.write_text(json.dumps(obj, ensure_ascii=False, indent=2), encoding="utf-8")
    return events


def post_control(action, timeout=3.0):
    data = json.dumps({"action": action}).encode("utf-8")
    req = urllib.request.Request("http://127.0.0.1:%d/api/control" % WEB_PORT, data=data,
                                 headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def send_control_command(seq, card_id, action, params, device_address, control_port):
    request = {
        "kind": "player.command", "schemaVersion": 1, "seq": seq,
        "deviceAddress": device_address, "groupId": int(device_address.split("/")[0]),
        "cardId": card_id, "action": action, "scope": "all",
        "params": params, "issuedAtUs": 0,
    }
    with socket.create_connection(("127.0.0.1", control_port), timeout=3) as sock:
        sock.sendall((json.dumps(request, separators=(",", ":")) + "\n").encode("utf-8"))
        sock.settimeout(1.0)
        try:
            return sock.recv(4096).decode("utf-8").strip()
        except socket.timeout:
            return ""


def wait_for_lines(get_segments, predicate, count, timeout=15.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        segments = get_segments()
        if predicate(segments):
            return segments
        time.sleep(0.1)
    raise RuntimeError("timeout waiting for %d lines; %s" %
                       (count, repr({k: v.splitlines()[-4:] for k, v in get_segments().items()})))


def verify_round(phase, offsets, expected_seqs):
    logs = {
        "ls": LIVE / "logs-av-all" / "lightshow-stdout.log",
        "gs": LIVE / "logs-av-all" / ("group-server-%d.log" % phase["groupId"]),
        "p0": LIVE / "logs-av-all" / ("player-%s.log" % phase["players"][0][1]),
        "p1": LIVE / "logs-av-all" / ("player-%s.log" % phase["players"][1][1]),
        "p2": LIVE / "logs-av-all" / ("player-%s.log" % phase["players"][2][1]),
    }

    def segments():
        return {k: read_new(p, offsets[k])[0] for k, p in logs.items()}

    def ready(segs):
        ls_lines = [ln for ln in segs["ls"].splitlines() if "已下发至 gw-av" in ln]
        gs_ok = [ln for ln in segs["gs"].splitlines() if "[player-gs] command " in ln and " ok=1 " in ln]
        gs_ack = [ln for ln in segs["gs"].splitlines() if "[player-gs] group-ack " in ln]
        p_events = [sum(1 for ln in segs["p%d" % i].splitlines() if "[player] EVENT " in ln)
                    for i in range(3)]
        return (len(ls_lines) >= 16 and len(gs_ok) >= 16 and len(gs_ack) >= 16
                and all(n >= 16 for n in p_events))

    segs = wait_for_lines(segments, ready, 16, timeout=18.0)

    ls_lines = [ln for ln in segs["ls"].splitlines() if "已下发至 gw-av" in ln][:16]
    gs_commands = [ln for ln in segs["gs"].splitlines() if "[player-gs] command " in ln][:16]
    gs_acks = [ln for ln in segs["gs"].splitlines() if "[player-gs] group-ack " in ln][:16]
    player_lines = {}
    for i in range(3):
        lines = [ln for ln in segs["p%d" % i].splitlines() if "[player] EVENT " in ln][:16]
        player_lines[i] = lines

    errors = []
    for idx, (event, type_id, action, value) in enumerate(CARDS):
        seq = expected_seqs[idx]
        eid = "e-av-%02d" % event
        if eid not in ls_lines[idx]:
            errors.append("LS[%d] expected %s, got %s" % (idx, eid, ls_lines[idx]))
        if ("seq=%d " % seq) not in gs_commands[idx] or ("card=%s " % type_id) not in gs_commands[idx] or " ok=1 " not in gs_commands[idx]:
            errors.append("GS cmd[%d] seq=%d: %s" % (idx, seq, gs_commands[idx]))
        if ("seq=%d " % seq) not in gs_acks[idx] or " ok=1 " not in gs_acks[idx] or " replies=3 " not in gs_acks[idx]:
            errors.append("GS ack[%d] seq=%d: %s" % (idx, seq, gs_acks[idx]))
        sync_keys = set()
        for i in range(3):
            ln = player_lines[i][idx]
            expected = ("seq=%d " % seq, "card=%s " % type_id, "action=%s " % action,
                        "unit=%d " % phase["unitId"], "avEvent=%d " % event,
                        "avValue=%d" % value)
            if not all(e in ln for e in expected):
                errors.append("P%d[%d] expected %s in %s" % (i, idx, expected, ln))
            m = re.search(r"epoch=(\S+) playback=(\S+) rev=(\S+) startAt=(\S+)", ln)
            sync_keys.add(m.groups() if m else None)
        if len(sync_keys) != 1 or None in sync_keys:
            errors.append("sync mismatch [%d]: %s" % (idx, sync_keys))
    return errors


def run_phase(phase_name, rounds, template, configs, env, node_proc, node_f):
    phase = PHASES[phase_name]
    log("=== Phase %s: deviceAddress=%s unitId=%d, %d rounds x 16 cards ===" %
        (phase_name, phase["deviceAddress"], phase["unitId"], rounds))

    project_path = LIVE / ("av-all-cards-%s.json" % phase_name)
    build_project(template, phase, project_path)

    gs_cfg, player_cfgs = configs[phase_name]
    gs_proc = gs_f = None
    player_procs = []
    ls_proc = ls_f = None
    try:
        gs_proc, gs_f = start_process(
            [str(GS_EXE), "--config", str(gs_cfg), "--db", str(LIVE / "av-all-cards-test.sqlite3"),
             "--expected-players", "3"],
            LIVE / "logs-av-all" / ("group-server-%d.log" % phase["groupId"]), env)
        if not wait_port(phase["controlPort"], 12):
            raise RuntimeError("group server control port not ready")
        for p_cfg, (_, guid, _) in zip(player_cfgs, phase["players"]):
            proc, f = start_process([str(PLAYER_EXE), "--config", str(p_cfg)],
                                    LIVE / "logs-av-all" / ("player-%s.log" % guid),
                                    env)
            player_procs.append((proc, f))
        time.sleep(1.5)
        gs_log = (LIVE / "logs-av-all" / ("group-server-%d.log" % phase["groupId"])).read_text(
            encoding="utf-8", errors="replace")
        if "members=3" not in gs_log and " READY " not in gs_log:
            log("group server log tail: " + " | ".join(gs_log.splitlines()[-6:]))

        ls_env = env.copy()
        if phase_name == "B":
            ls_env["LIGHTSHOW_SETTINGS_FILE"] = str(LIVE / "config-av-all" / "show-settings-1003.json")
        ls_proc, ls_f = start_process(
            [str(LS_EXE), "--project", str(project_path), "--web-port", str(WEB_PORT)],
            LIVE / "logs-av-all" / "lightshow-stdout.log", ls_env)
        if not wait_port(WEB_PORT, 12):
            raise RuntimeError("LightShowServer web port not ready")
        ls_boot = (LIVE / "logs-av-all" / "lightshow-stdout.log").read_text(
            encoding="utf-8", errors="replace")
        if "事件 16 个" not in ls_boot:
            raise RuntimeError("LightShowServer did not load 16 events:\n" + ls_boot[:1500])
        log("LightShowServer 已加载 16 张 AV 卡片事件")

        if phase_name == "B":
            # 修改设备地址后：旧 unitId=2 应被 3 个播放器拒绝（group-ack ok=0），
            # 新 unitId=3 应被 3 个播放器接受（group-ack ok=1 replies=3）。
            gs_log_path = LIVE / "logs-av-all" / ("group-server-%d.log" % phase["groupId"])

            def send_and_wait_ack(seq, unit):
                off = file_size(gs_log_path)
                send_control_command(seq, "av.cmd.play", "play",
                                     {"value": 1, "unitId": unit, "slave": unit},
                                     phase["deviceAddress"], phase["controlPort"])
                deadline = time.time() + 8.0
                while time.time() < deadline:
                    text, _ = read_new(gs_log_path, off)
                    match = re.search(r"\[player-gs\] group-ack seq=%d ok=(\d+) replies=(\d+)" % seq, text)
                    if match:
                        return int(match.group(1)), int(match.group(2))
                    time.sleep(0.1)
                raise RuntimeError("timeout waiting group-ack seq=%d" % seq)

            old_ok, old_replies = send_and_wait_ack(9001, 2)
            new_ok, new_replies = send_and_wait_ack(9002, 3)
            log("设备地址切换校验: old unitId=2 -> group-ack ok=%d replies=%d; "
                "new unitId=3 -> group-ack ok=%d replies=%d" %
                (old_ok, old_replies, new_ok, new_replies))
            if old_ok != 0 or new_ok != 1 or new_replies != 3:
                raise RuntimeError("device address unitId rejection check failed")

        logs = {
            "ls": LIVE / "logs-av-all" / "lightshow-stdout.log",
            "gs": LIVE / "logs-av-all" / ("group-server-%d.log" % phase["groupId"]),
        }
        for i, (_, guid, _) in enumerate(phase["players"]):
            logs["p%d" % i] = LIVE / "logs-av-all" / ("player-%s.log" % guid)

        # LightShowServer 的 m_transactionId 在每个进程内从 1 递增，作为 player.command.seq。
        seq_base = 0
        total_errors = []
        for rnd in range(1, rounds + 1):
            post_control("stop")
            time.sleep(0.15)
            offsets = {k: file_size(p) for k, p in logs.items()}
            post_control("start")
            seqs = list(range(seq_base + 1, seq_base + 17))
            seq_base += 16
            errors = verify_round(phase, offsets, seqs)
            post_control("stop")
            if errors:
                total_errors.extend(["round %d: %s" % (rnd, e) for e in errors])
                log("round %02d FAILED (%d issues)" % (rnd, len(errors)))
                for e in errors[:6]:
                    log("  " + e)
            else:
                log("round %02d OK   seq=%d..%d  16/16 cards x 3 players synced" %
                    (rnd, seqs[0], seqs[-1]))
            time.sleep(0.15)
        return total_errors
    finally:
        if ls_proc:
            stop_process(ls_proc, ls_f)
        for proc, f in reversed(player_procs):
            stop_process(proc, f)
        if gs_proc:
            stop_process(gs_proc, gs_f)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--rounds", type=int, default=10)
    args = parser.parse_args()

    kill_processes()
    shutil.rmtree(LIVE / "logs-av-all", ignore_errors=True)
    (LIVE / "logs-av-all").mkdir(parents=True, exist_ok=True)

    db = LIVE / "av-all-cards-test.sqlite3"
    prepare_db(db)
    configs = write_configs(LIVE / "config-av-all", db)
    template = load_project(LIVE / "av-live-project.json")

    env = os.environ.copy()
    env["PATH"] = str(QT_BIN) + os.pathsep + env.get("PATH", "")
    env["LIGHTSHOW_SETTINGS_FILE"] = str(LIVE / "show-settings.json")

    node_proc = node_f = None
    try:
        node_proc, node_f = start_process(
            [str(NODE_EXE), "--db", str(db), "--tcp-port", str(CENTER_PORT),
             "--udp-port", "0", "--ws-port", "0"],
            LIVE / "logs-av-all" / "node.log", env)
        if not wait_port(CENTER_PORT, 12):
            raise RuntimeError("upper server tcp-port not ready")

        errors_a = run_phase("A", args.rounds, template, configs, env, node_proc, node_f)
        errors_b = run_phase("B", args.rounds, template, configs, env, node_proc, node_f)
    finally:
        if node_proc:
            stop_process(node_proc, node_f)
        kill_processes()

    total = args.rounds * 2 * 16
    failures = len(errors_a) + len(errors_b)
    log("=== SUMMARY: %d rounds, %d card executions, %d issues ===" %
        (args.rounds * 2, total, failures))
    if failures:
        for e in (errors_a + errors_b)[:30]:
            log("  " + e)
        return 1
    log("ALL PASSED: 16 cards x %d rounds (unitId=2) + 16 cards x %d rounds (unitId=3)" %
        (args.rounds, args.rounds))
    return 0


if __name__ == "__main__":
    sys.exit(main())
