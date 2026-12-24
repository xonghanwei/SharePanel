#!/usr/bin/env python3
"""192.168.1.13 Linux 服务器全模块回归测试（网关 / 音频播放 / 终端分配 / 公共基础）。

只使用 Python 标准库；需要执行远端 shell 用例时可选安装 paramiko，
或直接在 192.168.1.13 上以 --local-shell 运行。

用法（Windows 侧）:
    python tests/e2e/server_full_regression.py --host 192.168.1.13 \
        --ssh-user xong --ssh-password 123 \
        --report docs/SERVER_REGRESSION_RESULTS.md

用法（Linux 服务器侧）:
    python3 tests/e2e/server_full_regression.py --host 127.0.0.1 --local-shell \
        --report docs/SERVER_REGRESSION_RESULTS.md

用例定义与说明见 docs/SERVER_REGRESSION_MATRIX.md。
公共代码（SDK / 协议 / 数据库 / 服务框架）修改后必须全量执行本脚本。
"""
import argparse
import json
import os
import re
import socket
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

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

GATEWAY_ACCOUNTS = (
    ("web-gateway", "secret", "smoke-web-proxy", 2, False, 1001),
    ("smoke-client", "smoke-secret", "guid-smoke", 3, False, 1001),
)
PLAYER_ACCOUNTS = (
    ("player-gs-mgmt", "player-gs-secret", "guid-player-gs-mgmt", 2, False, 1002),
    ("player-gs-term", "player-gs-term-secret", "guid-player-gs-term", 3, False, 1002),
    ("player-primary", "player-primary-secret", "guid-primary-player", 3, True, 1002),
    ("player-replica-1", "player-replica-1-secret", "guid-replica-1", 3, False, 1002),
    ("player-replica-2", "player-replica-2-secret", "guid-replica-2", 3, False, 1002),
)
SUPERVISOR_CONFIG = "/home/xong/SHarePanelSupervisor/config/sharepanel-supervisor.json"
SUPERVISOR_BIN = "/home/xong/SHarePanelSupervisor/build-linux/sharepanel-supervisor"
MANAGED_SERVERS = (
    "access-server",
    "log-server",
    "gateway-management-server",
    "av-management-server",
    "show-server",
    "packet-relay-server",
    "file-server",
    "av-management-ui",
)
PLAYER_GUIDS = ("guid-primary-player", "guid-replica-1", "guid-replica-2")
# 守护进程托管模式：主播与分播 1 由 supervisor 写 out.log，
# 房间内托管分播副本由 LocalReplicaSupervisor 写 replica.log。
PLAYER_LOG_FILES = (
    "/home/xong/logs/supervisor/player-primary.out.log",
    "/home/xong/logs/supervisor/player-replica-1.out.log",
    "/home/xong/spgs-data/replica/room-1-1002/replica.log",
)


class Runner:
    def __init__(self, args):
        self.args = args
        self.results = []
        self.started_players = []
        self.ssh = None
        if not args.local_shell:
            try:
                import paramiko
            except ImportError:
                raise SystemExit("远端 shell 用例需要 paramiko；请安装或使用 --local-shell")
            self.ssh = paramiko.SSHClient()
            self.ssh.set_missing_host_key_policy(paramiko.AutoAddPolicy())
            self.ssh.connect(args.ssh_host, username=args.ssh_user,
                             password=args.ssh_password, timeout=15)

    def close(self):
        if self.started_players:
            self.stop_players(self.started_players)
        if self.ssh:
            self.ssh.close()

    def shell(self, command, timeout=60):
        if self.ssh:
            _, out, err = self.ssh.exec_command(command, timeout=timeout)
            code = out.channel.recv_exit_status()
            return code, out.read().decode("utf-8", errors="replace"), err.read().decode("utf-8", errors="replace")
        proc = subprocess.run(["bash", "-lc", command], capture_output=True, text=True, timeout=timeout)
        return proc.returncode, proc.stdout, proc.stderr

    def last_player_lines(self, pattern):
        """每个播放器 GUID 取其日志中最新一条匹配行（避开历史轮次残留）。"""
        cmd = "for g in %s; do grep -hF \"%s\" %s 2>/dev/null | tail -n 1; done" % (
            " ".join(PLAYER_GUIDS),
            pattern.replace("{guid}", "$g"),
            " ".join(PLAYER_LOG_FILES),
        )
        _, out, _ = self.shell(cmd)
        return [line for line in out.splitlines() if line.strip()]

    def check(self, case_id, module, name, fn):
        try:
            ok, detail = fn()
            status = "PASS" if ok else "FAIL"
        except Exception as exc:  # noqa: BLE001 - test harness must capture all failures
            status = "FAIL"
            detail = "%s: %s" % (type(exc).__name__, exc)
        self.results.append({
            "id": case_id,
            "module": module,
            "name": name,
            "status": status,
            "detail": str(detail).replace("\n", " ").strip()[:400],
        })
        print("[%s] %-6s %-4s %s" % (status, module, case_id, name), flush=True)
        if status == "FAIL":
            print("       -> %s" % detail, flush=True)

    # ---- protocol helpers -------------------------------------------------
    def frame(self, port, obj, timeout=4.0, host=None):
        host = host or self.args.host
        payload = MAGIC + json.dumps(obj, separators=(",", ":")).encode("utf-8")
        with socket.create_connection((host, port), timeout=timeout) as sock:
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

    def auth(self, account, password, guid, name="regression", request_id=101):
        return self.frame(self.args.center_port, {
            "kind": "group.auth.req",
            "requestId": request_id,
            "account": account,
            "password": password,
            "guid": guid,
            "name": name,
        })

    def join(self, port, guid, token, name="regression", request_id=2):
        return self.frame(port, {
            "kind": "group.join.req",
            "requestId": request_id,
            "guid": guid,
            "name": name,
            "token": token,
        })

    def http(self, port, path="/"):
        url = "http://%s:%d%s" % (self.args.host, port, path)
        with urllib.request.urlopen(url, timeout=5) as resp:
            return resp.status, len(resp.read())

    def http_json(self, port, path, payload=None, cookie=None):
        headers = {"Accept": "application/json"}
        data = None
        if payload is not None:
            data = json.dumps(payload).encode("utf-8")
            headers["Content-Type"] = "application/json"
        if cookie:
            headers["Cookie"] = cookie
        req = urllib.request.Request(
            "http://%s:%d%s" % (self.args.host, port, path),
            data=data, headers=headers)
        with urllib.request.urlopen(req, timeout=5) as resp:
            return resp.status, resp.read().decode("utf-8", errors="replace"), resp.headers.get("Set-Cookie")

    def tcp_open(self, port):
        with socket.create_connection((self.args.host, port), timeout=3):
            return True

    def control_command(self, obj, expect_lines=1):
        with socket.create_connection((self.args.host, self.args.control_port), timeout=5) as sock:
            sock.settimeout(3.0)
            sock.sendall((json.dumps(obj, separators=(",", ":")) + "\n").encode("utf-8"))
            buf = b""
            deadline = time.time() + 2.0
            while buf.count(b"\n") < expect_lines and time.time() < deadline:
                try:
                    chunk = sock.recv(16384)
                    if not chunk:
                        break
                    buf += chunk
                except socket.timeout:
                    break
            return [json.loads(line) for line in buf.decode("utf-8").splitlines() if line.strip()]

    def make_command(self, seq, card_id, action, params, unit_id=2, device_address=None):
        return {
            "kind": "player.command",
            "schemaVersion": 1,
            "seq": seq,
            "deviceAddress": device_address or "1002/guid-primary-player",
            "groupId": 1002,
            "cardId": card_id,
            "action": action,
            "scope": "all",
            "params": dict(params, unitId=unit_id),
            "issuedAtUs": 0,
        }

    def players_running(self):
        code, out, _ = self.shell("pgrep -f 'sharepanel-player --config' | wc -l")
        return code == 0 and int(out.strip() or "0") >= 3

    def start_players(self, force_restart=False):
        # Player endpoints are supervised processes now; never pkill them or
        # launch duplicate copies (which would cause GUID conflicts).
        if force_restart:
            for name in ("player-primary", "player-replica-1"):
                self.shell("%s restart %s --config %s" %
                           (SUPERVISOR_BIN, name, SUPERVISOR_CONFIG))
            time.sleep(3.0)
        self.started_players = True

    def stop_players(self, _):
        return

    # ---- test cases ------------------------------------------------------
    def run_all(self):
        a = self.args

        # ============ A. 网关服务器 (GW) ============
        self.check("GW-01", "GW", "网关管理平台内嵌分组服务器与端口就绪", lambda: (
            all(self.tcp_open(p) for p in (a.gateway_port, a.intermediate_port, a.admin_port)),
            "ports %d/%d/%d open" % (a.gateway_port, a.intermediate_port, a.admin_port)))

        def gw_dispatch():
            r = self.auth("smoke-client", "smoke-secret", "guid-smoke")
            ok = (r.get("ok") is True and r.get("groupId") == 1001 and
                  r.get("groupServerHost") == "192.168.1.13" and
                  r.get("groupServerPort") == a.gateway_port and
                  bool(r.get("dispatchToken")))
            return ok, r
        self.check("GW-02", "GW", "网关管理端提升注册与分发表", gw_dispatch)

        for i, (acc, pw, guid, role_id, _, gid) in enumerate(GATEWAY_ACCOUNTS):
            self.check("GW-0%d" % (3 + i), "GW", "网关账号鉴权 %s" % acc, lambda acc=acc, pw=pw, guid=guid, role_id=role_id, gid=gid: (
                (lambda r: (r.get("ok") is True and r.get("groupId") == gid and
                            r.get("guid") == guid and r.get("clientRoleId") == role_id, r))(self.auth(acc, pw, guid))))

        def gw_join():
            r = self.join(a.gateway_port, "guid-smoke", "gateway-gs-token", "SmokeRegression")
            return (r.get("ok") is True and r.get("groupId") == 1001 and
                    r.get("primary") is False and r.get("roleId") == 3, r)
        self.check("GW-05", "GW", "网关终端加入分组 group.join.req", gw_join)

        def gw_bad_token():
            r = self.join(a.gateway_port, "guid-smoke", "bad-token")
            return (r.get("ok") is False and "dispatch token" in r.get("error", ""), r)
        self.check("GW-06", "GW", "网关错误 dispatchToken 拒绝加入", gw_bad_token)

        def gw_bad_password():
            r = self.auth("smoke-client", "wrong-password", "guid-smoke")
            return (r.get("ok") is False and "password" in r.get("error", ""), r)
        self.check("GW-07", "GW", "网关错误密码拒绝鉴权", gw_bad_password)

        def gw_unknown_account():
            r = self.auth("no-such-account", "x", "guid-no-such")
            return (r.get("ok") is False, r)
        self.check("GW-08", "GW", "网关未知账号拒绝鉴权", gw_unknown_account)

        def gw_web():
            code, size = self.http(a.admin_port, "/login")
            return (code == 200 and size > 100, "HTTP %d %d bytes" % (code, size))
        self.check("GW-09", "GW", "网关 Web 管理端登录页", gw_web)

        def gw_session_replaced():
            s1 = socket.create_connection((a.host, a.center_port), timeout=4)
            try:
                payload = MAGIC + json.dumps({
                    "kind": "group.auth.req", "requestId": 77,
                    "account": "smoke-client", "password": "smoke-secret",
                    "guid": "guid-smoke", "name": "SmokeRegression",
                }, separators=(",", ":")).encode()
                s1.sendall(struct.pack(">I", len(payload)) + payload)
                s1.settimeout(3.0)
                first = s1.recv(4096)
                # 第二个连接使用同一 guid 触发会话替换通知
                r2 = self.auth("smoke-client", "smoke-secret", "guid-smoke", request_id=78)
                notice = b""
                try:
                    while len(notice) < 4:
                        notice += s1.recv(4 - len(notice))
                    if len(notice) == 4:
                        n = struct.unpack(">I", notice)[0]
                        body = b""
                        while len(body) < n:
                            body += s1.recv(n - len(body))
                        obj = json.loads(body[len(MAGIC):].decode())
                        return (obj.get("kind") == "group.session.replaced" and r2.get("ok") is True, obj)
                except socket.timeout:
                    return False, "no group.session.replaced notice; first=%r" % first[:120]
            finally:
                s1.close()
        self.check("GW-10", "GW", "同 GUID 重鉴权触发会话替换通知", gw_session_replaced)

        # ============ B. 音频播放服务器 (AV) ============
        self.check("AV-01", "AV", "播放器分组服务器进程与端口就绪", lambda: (
            all(self.tcp_open(p) for p in (a.player_port, a.control_port)),
            "ports %d/%d open" % (a.player_port, a.control_port)))

        def av_dispatch():
            r = self.auth("player-primary", "player-primary-secret", "guid-primary-player")
            ok = (r.get("ok") is True and r.get("groupId") == 1002 and
                  r.get("groupServerHost") == "192.168.1.13" and
                  r.get("groupServerPort") == a.player_port and
                  r.get("dispatchToken") == "player-gs-token" and r.get("primary") is True)
            return ok, r
        self.check("AV-02", "AV", "播放器管理端提升注册与分发表", av_dispatch)

        for i, (acc, pw, guid, role_id, primary, gid) in enumerate(PLAYER_ACCOUNTS):
            self.check("AV-0%d" % (3 + i), "AV", "播放域账号鉴权 %s" % acc, lambda acc=acc, pw=pw, guid=guid, role_id=role_id, primary=primary, gid=gid: (
                (lambda r: (r.get("ok") is True and r.get("groupId") == gid and
                            r.get("guid") == guid and r.get("clientRoleId") == role_id and
                            r.get("primary") is primary, r))(self.auth(acc, pw, guid))))

        def av_join(guid, expect_primary):
            with socket.create_connection((a.host, a.center_port), timeout=4) as s:
                p = MAGIC + json.dumps({
                    "kind": "group.auth.req", "requestId": 91,
                    "account": "player-primary" if expect_primary else "player-replica-1",
                    "password": "player-primary-secret" if expect_primary else "player-replica-1-secret",
                    "guid": guid, "name": guid,
                }, separators=(",", ":")).encode()
                s.sendall(struct.pack(">I", len(p)) + p)
                time.sleep(0.15)
                r = self.join(a.player_port, guid, "player-gs-token", guid)
                return (r.get("ok") is True and r.get("groupId") == 1002 and
                        r.get("primary") is expect_primary and r.get("roleId") == 3, r)
        self.check("AV-08", "AV", "主播放器加入 1002 分组", lambda: av_join("guid-primary-player", True))
        self.check("AV-09", "AV", "分播放器加入 1002 分组", lambda: av_join("guid-replica-1", False))

        def av_bad_join():
            r = self.join(a.player_port, "guid-primary-player", "bad-token")
            return (r.get("ok") is False, r)
        self.check("AV-10", "AV", "播放器错误 dispatchToken 拒绝加入", av_bad_join)

        def av_not_dispatched():
            r = self.join(a.player_port, "ghost-player", "player-gs-token")
            return (r.get("ok") is False and "dispatched" in r.get("error", ""), r)
        self.check("AV-11", "AV", "未上联鉴权成员拒绝加入", av_not_dispatched)

        self.check("AV-12", "AV", "控制口合法命令仲裁", lambda: (
            (lambda r: (r.get("ok") is True and r.get("seq") == 401 and r.get("cardId") == "av.cmd.play", r))(
                self.control_command(self.make_command(401, "av.cmd.play", "play", {"value": 1}))[0])))

        def av_bad_param():
            r = self.control_command(self.make_command(402, "av.cmd.speed", "rate", {"value": 99}))[0]
            return (r.get("ok") is False and "0.5..3.0" in r.get("error", ""), r)
        self.check("AV-13", "AV", "控制口非法参数拒绝", av_bad_param)

        def av_bad_address():
            r = self.control_command(self.make_command(
                403, "av.cmd.play", "play", {"value": 1}, device_address="1003/guid-primary-player"))[0]
            return (r.get("ok") is False and "device address" in r.get("error", ""), r)
        self.check("AV-14", "AV", "跨组/非本组设备地址拒绝", av_bad_address)

        def av_all_cards():
            bad = []
            for idx, (card, action, params) in enumerate(CARDS):
                r = self.control_command(self.make_command(500 + idx, card, action, params))[0]
                if not (r.get("ok") is True and r.get("cardId") == card and r.get("seq") == 500 + idx):
                    bad.append((card, r))
            return (not bad, "16/16 ok" if not bad else bad)
        self.check("AV-15", "AV", "16 张 AV 卡片控制口全量映射", av_all_cards)

        def av_sync():
            # 前面的 join 探测使用相同 GUID 会替换注册表条目，因此强制重启 3 个真实播放器，
            # 保证注册表中恰好有 3 个在线成员后再验证同步与回执汇总。
            self.start_players(force_restart=True)
            lines = self.control_command(self.make_command(601, "av.cmd.play", "play", {"value": 1}), expect_lines=2)
            if len(lines) < 2:
                return False, "only %d ack line(s): %s" % (len(lines), lines)
            group_ack = lines[1]
            replies = group_ack.get("replies", [])
            guids = sorted(x.get("playerGuid") for x in replies)
            ok = (group_ack.get("ok") is True and len(replies) == 3 and
                  all(x.get("ok") for x in replies) and
                  guids == ["guid-primary-player", "guid-replica-1", "guid-replica-2"])
            detail = {"group_ack": group_ack}
            if ok:
                lines = self.last_player_lines("EVENT guid={guid} seq=601")
                events = []
                for line in lines:
                    m = re.search(r"epoch=(\d+) playback=(\d+) rev=(\d+) startAt=(\d+)", line)
                    if m:
                        events.append(m.groups())
                detail["events"] = events
                ok = len(events) == 3 and len(set(events)) == 1
            return ok, detail
        self.check("AV-16", "AV", "1 主 + 2 分播同步执行与 3 份回执汇总", av_sync)

        def av_unit_reject():
            self.start_players(force_restart=True)
            seq = 6000 + int(time.time()) % 10000
            lines = self.control_command(self.make_command(
                seq, "av.cmd.play", "play", {"value": 1}, unit_id=3), expect_lines=2)
            if len(lines) < 2:
                return False, "missing group-ack"
            group_ack = lines[1]
            # CommandAckCollector 在首个失败回执时立即结束汇总（fail-fast），
            # 因此 group-ack 为 ok=false 并附带 unitId 错误；其余 2 个 ack 在组服日志中核对。
            code, out, _ = self.shell(
                "grep -h 'ack seq=%d' /home/xong/logs/supervisor/av-management-server.out.log "
                "/home/xong/logs/sharepanel-player-group-server.service.log 2>/dev/null || true" % seq)
            rejected = [g for g in ("guid-primary-player", "guid-replica-1", "guid-replica-2")
                        if ("ack seq=%d player=%s ok=0" % (seq, g)) in out]
            ok = (group_ack.get("ok") is False and
                  "unitId does not match" in group_ack.get("error", "") and
                  len(rejected) == 3)
            return ok, {"group_ack": group_ack, "rejected": rejected}
        self.check("AV-17", "AV", "unitId=3 与 1002 绑定不符被播放器拒绝", av_unit_reject)

        # ============ C. 终端连接与分配 (TR) ============
        def tr_gw_alloc():
            r = self.auth("smoke-client", "smoke-secret", "guid-smoke", request_id=110)
            return (r.get("groupServerHost") == "192.168.1.13" and
                    r.get("groupServerPort") == a.gateway_port and
                    r.get("dispatchToken") == "gateway-gs-token", r)
        self.check("TR-01", "TR", "网关终端分配地址/令牌", tr_gw_alloc)

        def tr_player_alloc():
            r = self.auth("player-primary", "player-primary-secret", "guid-primary-player", request_id=111)
            return (r.get("groupServerHost") == "192.168.1.13" and
                    r.get("groupServerPort") == a.player_port and
                    r.get("dispatchToken") == "player-gs-token", r)
        self.check("TR-02", "TR", "播放器终端分配地址/令牌", tr_player_alloc)

        def tr_isolation():
            gw = self.auth("smoke-client", "smoke-secret", "guid-smoke", request_id=112)
            pl = self.auth("player-replica-2", "player-replica-2-secret", "guid-replica-2", request_id=113)
            ok = (gw.get("groupId") == 1001 and gw.get("groupServerPort") == a.gateway_port and
                  pl.get("groupId") == 1002 and pl.get("groupServerPort") == a.player_port and
                  gw.get("groupServerPort") != pl.get("groupServerPort"))
            return ok, {"gateway": gw, "player": pl}
        self.check("TR-03", "TR", "网关域与播放域分配隔离", tr_isolation)

        def tr_roles():
            mgmt = self.auth("player-gs-mgmt", "player-gs-secret", "guid-player-gs-mgmt", request_id=114)
            primary = self.auth("player-primary", "player-primary-secret", "guid-primary-player", request_id=115)
            replica = self.auth("player-replica-1", "player-replica-1-secret", "guid-replica-1", request_id=116)
            ok = (mgmt.get("clientRoleId") == 2 and mgmt.get("primary") is False and
                  primary.get("clientRoleId") == 3 and primary.get("primary") is True and
                  replica.get("clientRoleId") == 3 and replica.get("primary") is False)
            return ok, {"mgmt": mgmt.get("clientRoleId"), "primary": primary.get("primary"),
                        "replica": replica.get("primary")}
        self.check("TR-04", "TR", "管理端/主播/分播角色与主键", tr_roles)

        def tr_live_players():
            self.start_players(force_restart=True)
            states = []
            for _ in range(8):
                states = self.last_player_lines("[player] STATE guid={guid}")
                if len(states) >= 3 and sum(1 for s in states if "ready=1" in s and "failure=None" in s) >= 3:
                    break
                time.sleep(0.5)
            ok = (len(states) >= 3 and
                  sum(1 for s in states if "ready=1" in s and "failure=None" in s) >= 3 and
                  any("primary=1" in s for s in states))
            return ok, states[-3:]
        self.check("TR-05", "TR", "真实播放器进程上联与鉴权就绪", tr_live_players)

        def tr_bad_password_1002():
            r = self.auth("player-primary", "wrong", "guid-primary-player", request_id=117)
            return (r.get("ok") is False, r)
        self.check("TR-06", "TR", "播放终端错误密码拒绝", tr_bad_password_1002)

        def tr_guid_mismatch():
            r = self.auth("player-primary", "player-primary-secret", "guid-wrong", request_id=118)
            return (r.get("ok") is False, r)
        self.check("TR-07", "TR", "账号与 GUID 不匹配拒绝", tr_guid_mismatch)

        # ============ D. 公共基础与关联服务 (CM) ============
        self.check("CM-01", "CM", "接入服务器监听 19600", lambda: (
            self.tcp_open(a.center_port), "port %d open" % a.center_port))

        def cm_services():
            code, out, err = self.shell("systemctl is-active sharepanel-supervisor")
            if code != 0 or out.strip() != "active":
                return False, out + err
            code, out, err = self.shell(
                "%s status --config %s" % (SUPERVISOR_BIN, SUPERVISOR_CONFIG))
            try:
                import json
                data = json.loads(out)
                by_name = {p["name"]: p for p in data.get("processes", [])}
                bad = [n for n in MANAGED_SERVERS
                       if by_name.get(n, {}).get("state") != "running" or
                       (by_name[n].get("health") not in ("healthy", "unknown"))]
                return (not bad and all(n in by_name for n in MANAGED_SERVERS),
                        {"processCount": data.get("processCount"), "notRunningOrUnhealthy": bad})
            except Exception as exc:
                return False, "%s / %s" % (exc, out[:400] + err[:200])
        self.check("CM-02", "CM", "守护进程统一托管全部服务器且健康检查正常", cm_services)

        def cm_db():
            cmd = ("PGPASSWORD='%s' psql -h 127.0.0.1 -U postgres -d sharepanel -A -t "
                   "-c \"select count(*) from information_schema.tables where table_schema='public';\"") % a.pg_password
            code, out, err = self.shell(cmd)
            return (code == 0 and out.strip() == "8", (out or err).strip())
        self.check("CM-03", "CM", "PostgreSQL sharepanel 8 张表在线", cm_db)

        def cm_binding():
            cmd = ("PGPASSWORD='%s' psql -h 127.0.0.1 -U postgres -d sharepanel -A -F '|' -t "
                   "-c 'select group_id,account,guid from group_servers order by group_id;'") % a.pg_password
            code, out, _ = self.shell(cmd)
            lines = [x.strip() for x in out.splitlines() if x.strip()]
            expected = ["1001|web-gateway|smoke-web-proxy", "1002|player-gs-mgmt|guid-player-gs-mgmt"]
            # Additional groups may be bound to the same single-instance group
            # server, so require the baseline bindings as a subset.
            return (code == 0 and all(item in lines for item in expected), lines)
        self.check("CM-04", "CM", "group_servers 1001/1002 绑定", cm_binding)

        def cm_mqtt():
            script = """import socket
def conn(user,pw):
    s=socket.create_connection(('127.0.0.1',1883),timeout=3)
    name=user.encode()
    client=b'spgs-regression'
    payload=(b'\\x00\\x04MQTT\\x04\\xc2\\x00\\x3c'
             +len(client).to_bytes(2,'big')+client
             +len(name).to_bytes(2,'big')+name
             +len(pw).to_bytes(2,'big')+pw.encode())
    s.sendall(b'\\x10'+bytes([len(payload)])+payload)
    s.recv(1); rem=s.recv(1); body=s.recv(rem[0])
    s.close(); return body[1] if len(body)>1 else -1
print(conn('%s','%s'), conn('%s','wrong'))""" % (a.mqtt_user, a.mqtt_password, a.mqtt_user)
            cmd = "cat > /tmp/spgs_mqtt_probe.py <<'PYEOF'\n%s\nPYEOF\npython3 /tmp/spgs_mqtt_probe.py" % script
            code, out, err = self.shell(cmd)
            return (code == 0 and out.strip() == "0 5", (out or err).strip())
        self.check("CM-05", "CM", "MQTT 账号 mqtttst 认证与错密拒绝", cm_mqtt)

        def cm_lightshow():
            code, size = self.http(a.lightshow_port, "/")
            return (code == 200 and size > 1000, "HTTP %d %d bytes" % (code, size))
        self.check("CM-06", "CM", "LightShowServer Web 控制台", cm_lightshow)

        def cm_fileserver():
            c1, s1 = self.http(a.fileserver_http_port, "/")
            return (c1 == 200 and self.tcp_open(19605), "HTTP %d %d bytes + TCP 19605" % (c1, s1))
        self.check("CM-07", "CM", "FileServer HTTP/TCP 服务", cm_fileserver)

        def cm_ctest():
            dirs = (
                "/home/xong/SHarePanelPlayerGroupServer/build-linux",
                "/home/xong/SHarePanelLightShowServer/build-linux",
            )
            # 无桌面环境下排除 LightShowServer 的 GUI tst_ui（需 X11/OpenGL 窗口）。
            code, out, err = self.shell(
                "for d in %s; do [ -f \"$d/CTestTestfile.cmake\" ] || continue; "
                "(cd $d && ctest --output-on-failure -E tst_ui) || exit 1; done"
                % " ".join(dirs), timeout=300)
            return (code == 0, (out + err).strip()[-600:])
        self.check("CM-08", "CM", "Linux 核心 CTest 通过（无界面排除 tst_ui）", cm_ctest)

        def cm_web_state_logs():
            # 接入服务器管理页需要超级管理员登录态；其余功能服务器 Web 无需登录。
            _, _, set_cookie = self.http_json(
                a.admin_port, "/api/login", {"account": "admin", "password": "admin"})
            cookie = (set_cookie or "").split(";")[0]
            spec = (
                ("接入服务器", a.admin_port, cookie),
                ("网关管理服务器", 19622, None),
                ("音视频管理服务器", 19610, None),
                ("表演服务器", a.lightshow_port, None),
                ("分组通讯转接服务器", 19612, None),
                ("文件服务器", a.fileserver_http_port, None),
            )
            bad = []
            ok_list = []
            for name, port, ck in spec:
                try:
                    p_code, p_body, _ = self.http_json(port, "/", cookie=ck)
                    s_code, s_body, _ = self.http_json(port, "/api/state", cookie=ck)
                    l_code, l_body, _ = self.http_json(port, "/api/logs?limit=3", cookie=ck)
                    s_json = json.loads(s_body)
                    l_json = json.loads(l_body)
                    # 统一日志格式：有日志时校验 timestamp/server/event/type/message
                    entries = (l_json if isinstance(l_json, list)
                               else l_json.get("logs", l_json.get("entries", [])))
                    unified = all(
                        e.get("timestamp") and e.get("server") == name and
                        e.get("event") and e.get("type") and "message" in e
                        for e in entries)
                    no_log_panel = "运行日志" not in p_body
                    if (p_code == 200 and s_code == 200 and l_code == 200 and
                            s_json.get("displayName") == name and unified and no_log_panel):
                        ok_list.append(name)
                    else:
                        bad.append((name, p_code, s_code, l_code,
                                    s_json.get("displayName"), "unified=%s" % unified,
                                    "no_log_panel=%s" % no_log_panel))
                except Exception as exc:  # noqa: BLE001
                    bad.append((name, type(exc).__name__, str(exc)[:80]))
            return (not bad and len(ok_list) == 6,
                    "6/6 Web+/api/state+displayName+unified-log+无日志面板 OK" if not bad else bad)
        self.check("CM-09", "CM", "六台服务器 Web 状态、中文名称与统一日志格式", cm_web_state_logs)

        def cm_supervisor_web():
            code, body, _ = self.http_json(19620, "/api/state")
            data = json.loads(body)
            lcode, lbody, _ = self.http_json(19620, "/api/logs?name=access-server&limit=3")
            page_code, page_body, _ = self.http_json(19620, "/")
            procs = {p["name"]: p for p in data.get("processes", [])}
            missing = [n for n in MANAGED_SERVERS if procs.get(n, {}).get("state") != "running"]
            ui_capable = [n for n, p in procs.items() if p.get("uiCapable")]
            named = [p.get("displayName") for p in procs.values() if p.get("displayName")]
            ok = (code == 200 and data.get("ok") is True and
                  data.get("displayName") == "守护进程" and
                  data.get("processCount", 0) >= 10 and
                  data.get("runningCount") == data.get("processCount") and
                  not missing and len(ui_capable) >= 2 and
                  len(named) == len(procs) and
                  lcode == 200 and json.loads(lbody).get("ok") is True and
                  page_code == 200 and "/api/ui/visibility" in page_body and
                  "运行日志" not in page_body and
                  "<th>中文名称</th>" in page_body and
                  "<th>Web 地址</th>" in page_body and
                  all(procs[n].get("webUrl") for n in MANAGED_SERVERS
                      if n != "av-management-ui"))
            return ok, {"processCount": data.get("processCount"),
                        "runningCount": data.get("runningCount"),
                        "displayName": data.get("displayName"),
                        "namedProcesses": len(named),
                        "uiCapable": ui_capable, "web": data.get("web")}
        self.check("CM-10", "CM", "守护进程 Web 状态、Web 地址与日志接口", cm_supervisor_web)

        def cm_log_server():
            import datetime
            code, body, _ = self.http_json(19630, "/api/state")
            data = json.loads(body)
            lcode, lbody, _ = self.http_json(19630, "/api/logs?limit=500")
            logs = json.loads(lbody)
            pcode, pbody, _ = self.http_json(19630, "/")
            dcode, dbody, _ = self.http_json(19630, "/api/dates")
            dates = json.loads(dbody)
            today = datetime.datetime.now().strftime("%Y-%m-%d")
            tcode, tbody, _ = self.http_json(19630, "/api/logs?date=%s&limit=0" % today)
            today_logs = json.loads(tbody)
            srvcode, srvbody, _ = self.http_json(
                19630, "/api/logs?server=%E5%AE%88%E6%8A%A4%E8%BF%9B%E7%A8%8B&limit=500")
            srv_logs = json.loads(srvbody)
            entries = logs.get("entries", [])
            origins = {e.get("server") for e in entries}
            expected = {"接入服务器", "网关管理服务器", "音视频管理服务器",
                        "表演服务器", "分组通讯转接服务器", "文件服务器", "守护进程"}
            unified = all(e.get("timestamp") and e.get("server") and e.get("event") and
                          e.get("type") and "message" in e for e in entries)
            today_entries = today_logs.get("entries", [])
            today_ok = (tcode == 200 and today_logs.get("date") == today and
                        all(e.get("timestamp", "").startswith(today) for e in today_entries))
            daemon_forwarded = any(
                e.get("object") == "supervisor-daemon" for e in srv_logs.get("entries", []))
            ok = (code == 200 and data.get("displayName") == "日志服务器" and
                  data.get("serverCount", 0) >= 5 and
                  lcode == 200 and logs.get("format") == "unified-log-v1" and
                  unified and len(expected & origins) >= 5 and
                  pcode == 200 and "SharePanel 日志服务器" in pbody and
                  'id="dateFilter"' in pbody and 'id="todayBtn"' in pbody and
                  dcode == 200 and today in dates.get("dates", []) and
                  today_ok and daemon_forwarded)
            return ok, {"serverCount": data.get("serverCount"),
                        "logCount": data.get("logCount"),
                        "dates": dates.get("dates", [])[:3],
                        "todayEntries": len(today_entries),
                        "daemonForwarded": daemon_forwarded,
                        "origins": sorted(expected & origins)}
        self.check("CM-11", "CM", "日志服务器集中管理、日期筛选与守护进程日志上报", cm_log_server)

        def cm_watchdog():
            code, out, _ = self.shell(
                "grep -lE '\\[watchdog\\] enabled|watchdog enabled timeoutMs=' "
                "/home/xong/logs/supervisor/*.out.log /home/xong/logs/supervisor/*.err.log "
                "2>/dev/null | xargs -r -n1 basename | sed 's/\\.\\(out\\|err\\)\\.log$//' | sort -u")
            names = [x.strip() for x in out.splitlines() if x.strip()]
            required = {"access-server", "gateway-management-server",
                        "av-management-server", "packet-relay-server",
                        "show-server", "file-server", "log-server",
                        "player-primary", "player-replica-1", "av-management-ui"}
            ok = code == 0 and required.issubset(set(names))
            return ok, {"watchdogEnabled": len(names),
                        "missing": sorted(required - set(names))}
        self.check("CM-12", "CM", "全部托管服务器进程内嵌软件看门狗", cm_watchdog)

    def write_reports(self, report_path, json_path):
        counts = {"PASS": 0, "FAIL": 0}
        for r in self.results:
            counts[r["status"]] += 1
        lines = [
            "# 服务器全模块回归测试结果",
            "",
            "- 目标主机：`%s`" % self.args.host,
            "- 执行时间：`%s`" % time.strftime("%Y-%m-%d %H:%M:%S"),
            "- 总计：**%d** 项，PASS **%d**，FAIL **%d**" % (len(self.results), counts["PASS"], counts["FAIL"]),
            "- 用例定义与执行说明：`docs/SERVER_REGRESSION_MATRIX.md`",
            "- 自动化脚本：`tests/e2e/server_full_regression.py`",
            "",
            "| 用例 | 模块 | 测试项 | 结果 | 实际结果 / 证据 |",
            "|---|---|---|---|---|",
        ]
        for r in self.results:
            detail = r["detail"].replace("|", "\\|")
            lines.append("| %s | %s | %s | %s | %s |" %
                         (r["id"], r["module"], r["name"], r["status"], detail))
        Path(report_path).parent.mkdir(parents=True, exist_ok=True)
        Path(report_path).write_text("\n".join(lines) + "\n", encoding="utf-8")
        if json_path:
            Path(json_path).write_text(json.dumps({
                "host": self.args.host,
                "time": time.strftime("%Y-%m-%d %H:%M:%S"),
                "summary": counts,
                "cases": self.results,
            }, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print("\nSUMMARY: %d total, %d PASS, %d FAIL" %
              (len(self.results), counts["PASS"], counts["FAIL"]))
        return counts["FAIL"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.1.13")
    ap.add_argument("--ssh-host", default=None, help="SSH host (defaults to --host)")
    ap.add_argument("--ssh-user", default="xong")
    ap.add_argument("--ssh-password", default="123")
    ap.add_argument("--local-shell", action="store_true", help="run shell checks locally")
    ap.add_argument("--center-port", type=int, default=19600)
    ap.add_argument("--gateway-port", type=int, default=19601)
    ap.add_argument("--intermediate-port", type=int, default=19601)
    ap.add_argument("--player-port", type=int, default=19604)
    ap.add_argument("--control-port", type=int, default=19602)
    ap.add_argument("--admin-port", type=int, default=18080)
    ap.add_argument("--lightshow-port", type=int, default=18081)
    ap.add_argument("--fileserver-http-port", type=int, default=19606)
    ap.add_argument("--pg-password", default="123")
    ap.add_argument("--mqtt-user", default="mqtttst")
    ap.add_argument("--mqtt-password", default="123")
    ap.add_argument("--report", default="docs/SERVER_REGRESSION_RESULTS.md")
    ap.add_argument("--json-report", default=None)
    args = ap.parse_args()
    args.ssh_host = args.ssh_host or args.host

    runner = Runner(args)
    try:
        runner.run_all()
        return runner.write_reports(args.report, args.json_report)
    finally:
        runner.close()


if __name__ == "__main__":
    sys.exit(1 if main() else 0)
