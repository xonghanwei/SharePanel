#!/usr/bin/env python3
"""播放器端全链路端到端测试：管理端提升注册 + 主/分播放器同步闭环。

在隔离数据库副本上创建分组 1002、管理端/主播放器/分播放器账号与
group_servers 绑定，启动上层服务器、播放器分组服务器与 1 主 + 2 分播放器：
  1. 验证终端分发地址与管理端提升注册；
  2. 验证 3 个播放器均通过 SharePanelClientSdk 加入分组（group.join.req 未被破坏）；
  3. 控制中心 JSON 命令经仲裁后广播，3 个播放器收到相同 epoch/controlRev/startAt；
  4. 主播放器通过 BusinessPayload(Json) 主动下发命令，同样广播并汇总 3 份回执；
  5. 验证非法参数与跨组设备地址被拒绝。
不修改生产数据库。
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

MAGIC = b"SPGROUP1\n"
GROUP_ID = 1002
MGMT_ACCOUNT = "player-gs-mgmt"
MGMT_GUID = "guid-player-gs-mgmt"
MGMT_PASSWORD = "player-gs-secret"
TERM_ACCOUNT = "player-gs-term"
TERM_GUID = "guid-player-gs-term"
TERM_PASSWORD = "player-gs-term-secret"
PRIMARY_ACCOUNT = "player-primary"
PRIMARY_GUID = "guid-primary-player"
PRIMARY_PASSWORD = "player-primary-secret"
REPLICA_ACCOUNTS = (
    ("player-replica-1", "guid-replica-1", "player-replica-1-secret"),
    ("player-replica-2", "guid-replica-2", "player-replica-2-secret"),
)
DISPATCH_TOKEN = "player-gs-token"
CENTER_PORT = 19562
CLIENT_PORT = 19122
CONTROL_PORT = 19201


def derive(password, salt, iterations=20000):
    digest = hashlib.sha256(salt + password.encode()).digest()
    for _ in range(iterations - 1):
        digest = hashlib.sha256(digest).digest()
    return digest


def prepare_db(src, dst):
    import sqlite3

    shutil.copy2(src, dst)
    conn = sqlite3.connect(dst)
    now = int(time.time() * 1_000_000)
    group_row = conn.execute(
        "SELECT password_salt, password_hash, iterations FROM groups WHERE group_id=1001"
    ).fetchone()
    if group_row is None:
        raise RuntimeError("source database has no group 1001")
    # 生产库可能已绑定 1002；只清理隔离副本中的旧绑定，不触碰生产库。
    for table in ("group_servers", "client_accounts", "roles", "groups"):
        conn.execute("DELETE FROM %s WHERE group_id=?" % table, (GROUP_ID,))
    conn.execute(
        "INSERT INTO groups VALUES (?,?,?,?,?,?,?,?,?)",
        ("player-gs-admin", GROUP_ID, "PlayerGroupServerTest",
         group_row[0], group_row[1], group_row[2], now, 1, 0),
    )
    for role_id, name in ((1, "default"), (2, "管理端"), (3, "终端")):
        conn.execute("INSERT INTO roles VALUES (?,?,?,?)",
                     (GROUP_ID, role_id, name, now))

    def add_account(account, guid, password, role_id, group_role=0):
        salt = hashlib.sha256((account + "-salt").encode()).digest()[:8]
        conn.execute("INSERT INTO client_accounts VALUES (?,?,?,?,?,?,?,?,?,?,?,?)",
                     (account, guid, GROUP_ID, account, salt,
                      derive(password, salt), 20000, 1, now, 0, group_role, role_id))

    add_account(MGMT_ACCOUNT, MGMT_GUID, MGMT_PASSWORD, 2)
    add_account(TERM_ACCOUNT, TERM_GUID, TERM_PASSWORD, 3)
    add_account(PRIMARY_ACCOUNT, PRIMARY_GUID, PRIMARY_PASSWORD, 3, group_role=1)
    for account, guid, password in REPLICA_ACCOUNTS:
        add_account(account, guid, password, 3)
    conn.execute("INSERT INTO group_servers VALUES (?,?,?,?,?)",
                 (GROUP_ID, MGMT_ACCOUNT, MGMT_GUID, 1, now))
    conn.commit()
    if conn.execute("PRAGMA foreign_key_check").fetchall():
        raise RuntimeError("foreign key check failed on test database")
    conn.close()


def read_group_control(sock):
    header = b""
    while len(header) < 4:
        chunk = sock.recv(4 - len(header))
        if not chunk:
            raise RuntimeError("connection closed before length header")
        header += chunk
    size = struct.unpack(">I", header)[0]
    body = b""
    while len(body) < size:
        chunk = sock.recv(size - len(body))
        if not chunk:
            raise RuntimeError("connection closed before payload")
        body += chunk
    if not body.startswith(MAGIC):
        raise RuntimeError("unexpected group control magic")
    return json.loads(body[len(MAGIC):].decode("utf-8"))


def send_control_command(seq, card_id, action, params=None, device_address=None):
    if device_address is None:
        device_address = "%d/%s" % (GROUP_ID, PRIMARY_GUID)
    request = {
        "kind": "player.command",
        "schemaVersion": 1,
        "seq": seq,
        "deviceAddress": device_address,
        "groupId": GROUP_ID,
        "cardId": card_id,
        "action": action,
        "scope": "all",
        "params": params or {},
        "issuedAtUs": 0,
    }
    with socket.create_connection(("127.0.0.1", CONTROL_PORT), timeout=3) as sock:
        sock.sendall((json.dumps(request, separators=(",", ":")) + "\n").encode("utf-8"))
        line = b""
        while not line.endswith(b"\n"):
            chunk = sock.recv(4096)
            if not chunk:
                break
            line += chunk
    return json.loads(line.decode("utf-8").strip())


def wait_port(port, timeout=6.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.3):
                return True
        except OSError:
            time.sleep(0.1)
    return False


def wait_log(path, needle, timeout=8.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.isfile(path):
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                text = f.read()
            match = re.search(re.escape(needle), text)
            if match:
                return text, match
        time.sleep(0.1)
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        raise RuntimeError("timeout waiting for %r in %s\n%s" % (needle, path, f.read()[:800]))


def auth_terminal():
    return auth_account(TERM_ACCOUNT, TERM_PASSWORD, TERM_GUID, "PlayerTerm", 42)


def auth_account(account, password, guid, name, request_id):
    payload = MAGIC + json.dumps({
        "kind": "group.auth.req",
        "requestId": request_id,
        "account": account,
        "password": password,
        "guid": guid,
        "name": name,
    }, separators=(",", ":")).encode("utf-8")
    with socket.create_connection(("127.0.0.1", CENTER_PORT), timeout=3) as sock:
        sock.sendall(struct.pack(">I", len(payload)) + payload)
        return read_group_control(sock)


def join_group_server(host, port, guid, name, token):
    payload = MAGIC + json.dumps({
        "kind": "group.join.req",
        "requestId": 2,
        "guid": guid,
        "name": name,
        "token": token,
    }, separators=(",", ":")).encode("utf-8")
    with socket.create_connection((host, port), timeout=3) as sock:
        sock.sendall(struct.pack(">I", len(payload)) + payload)
        return read_group_control(sock)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--db-source", required=True, help="production SQLite path (read-only)")
    ap.add_argument("--node-exe", required=True, help="sharepanel-node.exe path")
    ap.add_argument("--player-gs-exe", required=True, help="sharepanel-player-group-server.exe path")
    ap.add_argument("--player-exe", required=True, help="sharepanel-player.exe path")
    ap.add_argument("--qt-bin", default="C:/Qt/6.12.0/mingw_64/bin",
                    help="Qt6 runtime bin directory")
    args = ap.parse_args()

    workdir = tempfile.mkdtemp(prefix="spgs_e2e_")
    db = os.path.join(workdir, "test_groups.sqlite3")
    prepare_db(args.db_source, db)
    env = os.environ.copy()
    if os.path.isdir(args.qt_bin):
        env["PATH"] = args.qt_bin + os.pathsep + env.get("PATH", "")

    logs = {}
    procs = []

    def write_config(name, data):
        path = os.path.join(workdir, name + ".json")
        with open(path, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=2, ensure_ascii=False)
        return path

    def start(name, command):
        log_path = os.path.join(workdir, name + ".log")
        logs[name] = log_path
        handle = open(log_path, "w", encoding="utf-8")
        procs.append((handle, subprocess.Popen(
            command, env=env, stdout=handle, stderr=subprocess.STDOUT, text=True)))
        return handle

    gs_config = write_config("player-group-server", {
        "groupId": GROUP_ID,
        "clientPort": CLIENT_PORT,
        "controlPort": CONTROL_PORT,
        "expectedPlayers": 0,
        "dispatchToken": DISPATCH_TOKEN,
        "db": db,
        "dataRoot": os.path.join(workdir, "data"),
        "centerHost": "127.0.0.1",
        "centerPort": CENTER_PORT,
        "account": MGMT_ACCOUNT,
        "password": MGMT_PASSWORD,
        "guid": MGMT_GUID,
        "centerClientHost": "127.0.0.1",
        "watchdogTimeoutMs": 30000,
    })

    primary_command = {
        "kind": "player.command",
        "schemaVersion": 1,
        "seq": 200,
        "deviceAddress": "%d/%s" % (GROUP_ID, PRIMARY_GUID),
        "groupId": GROUP_ID,
        "cardId": "av.cmd.play",
        "action": "play",
        "scope": "all",
        "params": {},
        "issuedAtUs": 0,
    }

    try:
        start("node", [args.node_exe, "--db", db, "--tcp-port", str(CENTER_PORT),
                       "--udp-port", "0", "--ws-port", "0"])
        if not wait_port(CENTER_PORT):
            raise RuntimeError("sharepanel-node did not start: " + open(logs["node"]).read()[:400])

        start("gs", [args.player_gs_exe, "--config", gs_config])
        for port in (CLIENT_PORT, CONTROL_PORT):
            if not wait_port(port):
                raise RuntimeError("player group server did not open port %d\n%s" %
                                   (port, open(logs["gs"]).read()[:600]))

        reply = auth_terminal()
        assert reply.get("ok") is True, reply
        assert reply.get("groupId") == GROUP_ID, reply
        assert reply.get("groupServerPort") == CLIENT_PORT, reply
        assert reply.get("dispatchToken") == DISPATCH_TOKEN, reply
        print("[PASS] management_promotion_e2e: terminal dispatched to player group server")

        # 显式验证配置文件中的播放器账号 + 密码能连上上层服务器，
        # 并被分配到播放器管理端（分组服务器）的入组地址。
        config_dir = os.path.abspath(os.path.join(
            os.path.dirname(__file__), "..", "..", "config"))
        example_players = (
            ("player-primary.example.json", True),
            ("player-replica-1.example.json", False),
            ("player-replica-2.example.json", False),
        )
        for request_id, (filename, expected_primary) in enumerate(example_players, 10):
            with open(os.path.join(config_dir, filename), "r", encoding="utf-8") as f:
                credentials = json.load(f)
            auth = auth_account(
                credentials["account"], credentials["password"],
                credentials["guid"], credentials["name"], request_id)
            assert auth.get("ok") is True, (filename, auth)
            assert auth.get("groupId") == GROUP_ID, (filename, auth)
            assert auth.get("primary") is expected_primary, (filename, auth)
            assert auth.get("groupServerHost") == "127.0.0.1", (filename, auth)
            assert auth.get("groupServerPort") == CLIENT_PORT, (filename, auth)
            assert auth.get("dispatchToken") == DISPATCH_TOKEN, (filename, auth)
            join = join_group_server(
                auth["groupServerHost"], auth["groupServerPort"],
                credentials["guid"], credentials["name"], auth["dispatchToken"])
            assert join.get("ok") is True, (filename, join)
            assert join.get("groupId") == GROUP_ID, (filename, join)
            assert join.get("primary") is expected_primary, (filename, join)
            print("[PASS] player_auth_dispatch_e2e: %s (account=%s guid=%s primary=%s) "
                  "-> group=%s server=%s:%s token=%s" %
                  (filename, credentials["account"], credentials["guid"],
                   auth["primary"], auth["groupId"], auth["groupServerHost"],
                   auth["groupServerPort"], auth["dispatchToken"]))
        wrong_password = auth_account(PRIMARY_ACCOUNT, "wrong-password",
                                      PRIMARY_GUID, "BadPlayer", 199)
        assert wrong_password.get("ok") is False, wrong_password
        assert not wrong_password.get("groupServerHost"), wrong_password
        assert not wrong_password.get("groupServerPort"), wrong_password
        print("[PASS] player_auth_dispatch_e2e: wrong password rejected, no dispatch info")

        player_specs = [
            ("primary", PRIMARY_ACCOUNT, PRIMARY_GUID, PRIMARY_PASSWORD, "1"),
            ("replica1", REPLICA_ACCOUNTS[0][0], REPLICA_ACCOUNTS[0][1],
             REPLICA_ACCOUNTS[0][2], "0"),
            ("replica2", REPLICA_ACCOUNTS[1][0], REPLICA_ACCOUNTS[1][1],
             REPLICA_ACCOUNTS[1][2], "0"),
        ]
        for name, account, guid, password, _ in player_specs:
            player_config = {
                "centerHost": "127.0.0.1",
                "centerPort": CENTER_PORT,
                "account": account,
                "password": password,
                "guid": guid,
                "name": guid,
            }
            if name == "primary":
                player_config["commandOnReady"] = primary_command
                player_config["commandDelayMs"] = 2500
            config_path = write_config(name, player_config)
            start(name, [args.player_exe, "--config", config_path])

        for name, _, guid, _, expected_primary in player_specs:
            wait_log(logs[name], "ready=1 group=%u primary=%s" % (GROUP_ID, expected_primary))
            wait_log(logs[name], "DISPATCH guid=%s host=127.0.0.1 port=%u token=%s" %
                     (guid, CLIENT_PORT, DISPATCH_TOKEN))
            print("[PASS] player joined via SharePanelClientSdk: %s primary=%s "
                  "assigned=%s:%d" % (guid, expected_primary, "127.0.0.1", CLIENT_PORT))

        # 1) 控制中心命令 → 仲裁 → JSON 数据负荷广播 → 3 份回执汇总
        control_ack = send_control_command(100, "av.cmd.volume", "volume", {"value": 66})
        assert control_ack.get("kind") == "group.command.ack", control_ack
        assert control_ack.get("ok") is True, control_ack
        assert control_ack.get("cardId") == "av.cmd.volume", control_ack
        sync_markers = []
        for name, _, guid, _, _ in player_specs:
            text, _ = wait_log(logs[name], "seq=100 card=av.cmd.volume action=volume")
            line = [ln for ln in text.splitlines() if "seq=100 card=av.cmd.volume" in ln][-1]
            rev = int(re.search(r"rev=(\d+)", line).group(1))
            start_at = int(re.search(r"startAt=(-?\d+)", line).group(1))
            epoch = int(re.search(r"epoch=(\d+)", line).group(1))
            sync_markers.append((epoch, rev, start_at))
        assert len(set(sync_markers)) == 1, sync_markers
        wait_log(logs["gs"], "[player-gs] group-ack seq=100 ok=1 replies=3")
        print("[PASS] player_command_e2e: synchronized event epoch=%d controlRev=%d "
              "startAt=%d, 3 acks aggregated" % sync_markers[0])

        # 2) 主播放器通过 BusinessPayload(Json) 主动下发命令
        wait_log(logs["primary"], "primary-command sent=1")
        for name, _, _, _, _ in player_specs:
            wait_log(logs[name], "seq=200 card=av.cmd.play action=play")
        wait_log(logs["gs"], "[player-gs] group-ack seq=200 ok=1 replies=3")
        print("[PASS] primary_payload_e2e: primary player command broadcast to all players")

        # 3) 非法参数与跨组设备地址拒绝
        bad_ack = send_control_command(101, "av.cmd.volume", "volume", {"value": 150})
        assert bad_ack.get("ok") is False, bad_ack
        assert "0..99" in bad_ack.get("error", ""), bad_ack
        wrong_device = send_control_command(
            102, "av.cmd.volume", "volume", {"value": 50}, "1001/" + PRIMARY_GUID)
        assert wrong_device.get("ok") is False, wrong_device
        print("[PASS] validation_e2e: invalid params and cross-group device address rejected")
        return 0
    finally:
        for handle, proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=2)
            handle.close()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
