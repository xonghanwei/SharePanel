#!/usr/bin/env python3
"""P2 Drogon 升级 Web + WS 端到端测试（三类分组服务器双栈并行与降级回退）。

覆盖：
  DP-08 三类分组服务器旧 Qt Web 与 Drogon Web 的 HTML / API 契约逐路径一致
  DP-09 三类分组服务器旧 QWebSocketServer 与 Drogon /ws/monitor 的 tick 与 ping/pong 一致
  DP-10 跨栈 WS 广播：经 Drogon WS 发送 ping，旧 WS 与 Drogon WS 均收到 pong
  DP-11 独立实例降级回退：--drogon-web-port 0 时仅旧 Web 可用，启用后双栈可用
  DP-12 100 并发请求三组 Drogon Web 无错误

用法：
  python3 tests/e2e/drogon_p2_e2e.py [--host 127.0.0.1]
      [--group-server-bin /home/xong/SHarePanelGroupServer/build-linux/sharepanel-group-server]
"""
import argparse
import base64
import concurrent.futures
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request


class WsClient:
    def __init__(self, host, port, path="/ws/monitor", timeout=5):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        handshake = (
            "GET %s HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n" % (path, host, port, key)
        )
        self.sock.sendall(handshake.encode("ascii"))
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise EOFError("handshake closed")
            buf += chunk
        head, self.buf = buf.split(b"\r\n\r\n", 1)
        if b"101" not in head.split(b"\r\n")[0]:
            raise RuntimeError("handshake failed: %r" % head[:120])

    def send_text(self, text):
        payload = text.encode("utf-8")
        mask = os.urandom(4)
        header = bytes([0x81, 0x80 | len(payload)]) + mask
        self.sock.sendall(header + bytes(
            b ^ mask[i % 4] for i, b in enumerate(payload)))

    def _read_frame(self, deadline):
        while True:
            self.sock.settimeout(max(0.05, deadline - time.time()))
            while len(self.buf) < 2:
                chunk = self.sock.recv(4096)
                if not chunk:
                    raise EOFError("socket closed")
                self.buf += chunk
            op = self.buf[0] & 0x0F
            length = self.buf[1] & 0x7F
            idx = 2
            if length == 126:
                while len(self.buf) < 4:
                    self.buf += self.sock.recv(4096)
                length = struct.unpack("!H", self.buf[2:4])[0]
                idx = 4
            elif length == 127:
                while len(self.buf) < 10:
                    self.buf += self.sock.recv(4096)
                length = struct.unpack("!Q", self.buf[2:10])[0]
                idx = 10
            while len(self.buf) < idx + length:
                chunk = self.sock.recv(4096)
                if not chunk:
                    raise EOFError("truncated frame")
                self.buf += chunk
            payload = self.buf[idx:idx + length]
            self.buf = self.buf[idx + length:]
            if op in (0x1, 0x2):
                return op, payload.decode("utf-8", errors="replace")
            if op == 0x8:
                raise EOFError("close frame")

    def recv_text(self, timeout=3.0):
        return self._read_frame(time.time() + timeout)[1]

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def request(host, port, method, path, body=None, timeout=5):
    url = "http://%s:%d%s" % (host, port, path)
    data = None
    headers = {"Accept": "application/json"}
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, resp.read().decode("utf-8", errors="replace")
    except urllib.error.HTTPError as exc:
        return exc.code, exc.read().decode("utf-8", errors="replace")


def wait_ready(host, port, path, timeout=12):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if request(host, port, "GET", path, timeout=1)[0] == 200:
                return True
        except Exception:
            pass
        time.sleep(0.15)
    return False


def terminate(proc, timeout=8):
    if proc is None or proc.poll() is not None:
        return True
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=timeout)
        return True
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=3)
        return False


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--group-server-bin",
                    default="/home/xong/SHarePanelGroupServer/build-linux/sharepanel-group-server")
    args = ap.parse_args()

    results = []

    def check(case, ok, detail=""):
        results.append((case, bool(ok), detail))
        print("%s %-6s %s" % ("PASS" if ok else "FAIL", case, detail))

    pairs = [
        ("分组通讯转接服务器", 19612, 19633, 19613),
        ("网关管理服务器", 19622, 19634, 19623),
        ("音视频管理服务器", 19610, 19635, 19611),
    ]
    api_paths = ["/", "/api/state", "/api/health", "/api/servers", "/api/logs",
                 "/api/rooms", "/api/players", "/api/clients?groupId=1003"]

    # DP-08 HTTP parity
    mismatches = []
    for name, legacy, drogon, _ in pairs:
        for path in api_paths:
            s1, b1 = request(args.host, legacy, "GET", path)
            s2, b2 = request(args.host, drogon, "GET", path)
            if s1 != s2 or b1 != b2:
                mismatches.append("%s %s (%s/%s vs %s/%s)" %
                                  (name, path, s1, len(b1), s2, len(b2)))
    check("DP-08", not mismatches,
          "3 pairs x %d paths identical; mismatches=%s" %
          (len(api_paths), mismatches))

    # DP-09 WS tick & ping/pong parity
    ws_details = []
    ws_ok = True
    for name, legacy, drogon, legacy_ws in pairs:
        try:
            c1 = WsClient(args.host, legacy_ws)
            c2 = WsClient(args.host, drogon)
            t1 = c1.recv_text(timeout=3.0)
            t2 = c2.recv_text(timeout=3.0)
            j1, j2 = json.loads(t1), json.loads(t2)
            tick_same = j1.get("kind") == j2.get("kind") == "monitor.tick" and \
                        j1.get("identity") == j2.get("identity") and \
                        set(j1.keys()) == set(j2.keys())
            start = time.time()
            c1.send_text("ping")
            c2.send_text("ping")
            p1 = c1.recv_text(timeout=2.0)
            p2 = c2.recv_text(timeout=2.0)
            latency_ms = (time.time() - start) * 1000
            ok = tick_same and p1 == "pong" and p2 == "pong" and latency_ms < 500
            ws_ok = ws_ok and ok
            ws_details.append("%s:%s(%.0fms)" %
                              (j2.get("identity"), "ok" if ok else "diff", latency_ms))
            c1.close()
            c2.close()
        except Exception as exc:
            ws_ok = False
            ws_details.append("%s:ERR(%s)" % (name, exc))
    check("DP-09", ws_ok, "; ".join(ws_details))

    # DP-10 cross-stack WS broadcast: ping on Drogon WS -> legacy WS + Drogon WS pong
    cross_ok = True
    cross_details = []
    for name, legacy, drogon, legacy_ws in pairs:
        c1 = None
        c2 = None
        try:
            c1 = WsClient(args.host, legacy_ws)
            c2 = WsClient(args.host, drogon)
            c1.recv_text(timeout=3.0)
            c2.recv_text(timeout=3.0)
            c2.send_text("ping")
            p1 = c1.recv_text(timeout=2.0)
            p2 = c2.recv_text(timeout=2.0)
            ok = p1 == "pong" and p2 == "pong"
            cross_ok = cross_ok and ok
            cross_details.append("%s:%s" % (name, "ok" if ok else "diff"))
        except Exception as exc:
            cross_ok = False
            cross_details.append("%s:ERR(%s)" % (name, exc))
        finally:
            if c1: c1.close()
            if c2: c2.close()
    check("DP-10", cross_ok, "; ".join(cross_details))

    # DP-12 100 concurrent requests across three Drogon endpoints
    def hit(i):
        _, legacy, drogon, _ = pairs[i % len(pairs)]
        code, _ = request(args.host, drogon, "GET", "/api/state", timeout=6)
        return code

    with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
        codes = list(pool.map(hit, range(100)))
    check("DP-12", all(c == 200 for c in codes),
          "100 concurrent requests ok=%d/100" % sum(1 for c in codes if c == 200))

    # DP-11 isolated rollback + dual-stack verification on a temporary group server
    tmp = tempfile.mkdtemp(prefix="drogon-p2-")
    proc = None
    try:
        legacy_port = free_port()
        legacy_ws_port = free_port()
        drogon_port = free_port()
        cfg_path = os.path.join(tmp, "group-server.json")
        cfg = {
            "instanceName": "DrogonP2Rollback",
            "maxGroups": 2,
            "defaults": {"dbDriver": "postgres", "pgHost": "127.0.0.1",
                         "pgPort": 5432, "pgDb": "sharepanel", "pgUser": "postgres",
                         "uplink": False, "managementPromotion": False},
            "groups": [{"groupId": 1003, "name": "P2回退域",
                        "clientPort": free_port(), "dispatchToken": "p2-token"}],
            "web": {"enabled": True, "host": "127.0.0.1", "port": legacy_port,
                    "wsPort": legacy_ws_port, "privateOnly": True},
            "ui": {"enabled": False},
        }
        with open(cfg_path, "w", encoding="utf-8") as fp:
            json.dump(cfg, fp)
        out = open(os.path.join(tmp, "group.out"), "w", encoding="utf-8")
        proc = subprocess.Popen(
            [args.group_server_bin, "--config", cfg_path, "--drogon-web-port", "0"],
            stdout=out, stderr=subprocess.STDOUT)
        rb_ok = wait_ready("127.0.0.1", legacy_port, "/api/state")
        rb_drogon_closed = False
        try:
            request("127.0.0.1", drogon_port, "GET", "/api/state", timeout=1)
        except Exception:
            rb_drogon_closed = True
        ok_stop = terminate(proc)
        proc = None

        proc = subprocess.Popen(
            [args.group_server_bin, "--config", cfg_path,
             "--drogon-web-port", str(drogon_port)],
            stdout=out, stderr=subprocess.STDOUT)
        dual_ok = wait_ready("127.0.0.1", legacy_port, "/api/state") and \
                  wait_ready("127.0.0.1", drogon_port, "/api/state")
        s1, b1 = request("127.0.0.1", legacy_port, "GET", "/api/state")
        s2, b2 = request("127.0.0.1", drogon_port, "GET", "/api/state")
        dual_same = s1 == s2 == 200 and b1 == b2
        ws_cross = False
        if dual_ok:
            c1 = WsClient("127.0.0.1", legacy_ws_port)
            c2 = WsClient("127.0.0.1", drogon_port)
            c1.recv_text(timeout=3.0)
            c2.recv_text(timeout=3.0)
            c2.send_text("ping")
            ws_cross = c1.recv_text(timeout=2.0) == "pong" and \
                       c2.recv_text(timeout=2.0) == "pong"
            c1.close()
            c2.close()
        ok_exit = terminate(proc)
        proc = None
        out.close()
        check("DP-11", rb_ok and rb_drogon_closed and ok_stop and
              dual_ok and dual_same and ws_cross and ok_exit,
              "rollback=%s/%s dual=%s stateSame=%s wsCross=%s exit=%s" %
              (rb_ok, rb_drogon_closed, dual_ok, dual_same, ws_cross, ok_exit))
    finally:
        terminate(proc)
        shutil.rmtree(tmp, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("TOTAL %d/%d PASS" % (passed, len(results)))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
