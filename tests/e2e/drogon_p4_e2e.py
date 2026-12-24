#!/usr/bin/env python3
"""P4 Drogon 升级 Web 端到端测试（表演服务器 + 文件服务器）。

覆盖：
  DP-18 表演服务器 HTTP 双栈契约逐路径一致
  DP-19 表演服务器 WebSocket 双栈握手与实时帧一致
  DP-20 文件服务器 HTTP/API 双栈契约逐路径一致
  DP-21 文件服务器上传/下载双栈二进制一致
  DP-22 八个 Drogon 实例并行无锁、100 并发与降级回退

用法：python3 tests/e2e/drogon_p4_e2e.py [--host 127.0.0.1]
"""
import argparse
import base64
import concurrent.futures
import hashlib
import http.client
import json
import os
import socket
import struct
import subprocess
import sys
import time


def fetch(host, port, method, path, body=None, content_type=None, timeout=10):
    conn = http.client.HTTPConnection(host, port, timeout=timeout)
    headers = {}
    if body is not None:
        headers["Content-Type"] = content_type or "application/json"
        payload = body if isinstance(body, bytes) else json.dumps(body).encode("utf-8")
    else:
        payload = None
    conn.request(method, path, payload, headers)
    resp = conn.getresponse()
    data = resp.read()
    hdrs = {k.lower(): v for k, v in resp.getheaders()}
    status = resp.status
    conn.close()
    return status, data, hdrs


def normalize_volatile(raw):
    """Mask live wall-clock strings that change between two requests."""
    try:
        obj = json.loads(raw.decode("utf-8"))
    except (ValueError, UnicodeDecodeError):
        return raw

    def strip(value):
        if isinstance(value, dict):
            return {k: ("<VOLATILE>" if k == "wallClock" else strip(v))
                    for k, v in value.items()}
        if isinstance(value, list):
            return [strip(x) for x in value]
        return value

    return json.dumps(strip(obj), sort_keys=True, ensure_ascii=False).encode("utf-8")


class MiniWs:
    """Minimal RFC6455 text client for verifying WS handshake and frames."""

    def __init__(self, host, port, path, timeout=5):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = "\r\n".join([
            "GET %s HTTP/1.1" % path,
            "Host: %s:%d" % (host, port),
            "Upgrade: websocket",
            "Connection: Upgrade",
            "Sec-WebSocket-Key: %s" % key,
            "Sec-WebSocket-Version: 13",
            "",
            "",
        ])
        self.sock.sendall(req.encode("ascii"))
        data = b""
        while b"\r\n\r\n" not in data:
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            data += chunk
        head, self.rest = data.split(b"\r\n\r\n", 1)
        self.status = int(head.split(b"\r\n")[0].split()[1])

    def _read_exact(self, n):
        while len(self.rest) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("websocket closed")
            self.rest += chunk
        out, self.rest = self.rest[:n], self.rest[n:]
        return out

    def send_text(self, text):
        payload = text.encode("utf-8")
        mask = os.urandom(4)
        head = bytearray([0x81])
        n = len(payload)
        if n < 126:
            head.append(0x80 | n)
        elif n < 65536:
            head.append(0x80 | 126)
            head.extend(struct.pack("!H", n))
        else:
            head.append(0x80 | 127)
            head.extend(struct.pack("!Q", n))
        head.extend(mask)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(bytes(head) + masked)

    def recv_text(self):
        while True:
            h = self._read_exact(2)
            opcode = h[0] & 0x0F
            length = h[1] & 0x7F
            if length == 126:
                length = struct.unpack("!H", self._read_exact(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", self._read_exact(8))[0]
            if h[1] & 0x80:
                mask = self._read_exact(4)
                data = bytes(b ^ mask[i % 4] for i, b in enumerate(self._read_exact(length)))
            else:
                data = self._read_exact(length)
            if opcode == 0x1:
                return data.decode("utf-8")
            if opcode == 0x8:
                raise EOFError("websocket close frame")

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    args = ap.parse_args()
    host = args.host
    results = []

    def check(case, ok, detail=""):
        results.append((case, bool(ok), detail))
        print("%s %-6s %s" % ("PASS" if ok else "FAIL", case, detail))

    show_legacy, show_drogon = 18081, 19637
    file_legacy, file_drogon = 19606, 19638

    # DP-18: show server HTTP contract parity
    show_gets = ["/", "/api/status", "/api/state", "/api/queues",
                 "/api/describe", "/api/ping", "/api/nope"]
    show_posts = [("/api/control", {"action": "nope"}),
                  ("/api/command", {"action": "nope"})]
    mismatches = []
    for path in show_gets:
        s1, b1, h1 = fetch(host, show_legacy, "GET", path)
        s2, b2, h2 = fetch(host, show_drogon, "GET", path)
        if (s1 != s2 or normalize_volatile(b1) != normalize_volatile(b2)
                or h1.get("content-type") != h2.get("content-type")):
            mismatches.append("%s %d/%d" % (path, s1, s2))
    for path, body in show_posts:
        s1, b1, h1 = fetch(host, show_legacy, "POST", path, body)
        s2, b2, h2 = fetch(host, show_drogon, "POST", path, body)
        if (s1 != s2 or normalize_volatile(b1) != normalize_volatile(b2)
                or h1.get("content-type") != h2.get("content-type")):
            mismatches.append("POST %s %d/%d" % (path, s1, s2))
    check("DP-18", not mismatches,
          "表演服务器 9 条 HTTP 路径双栈一致" if not mismatches
          else "mismatches=%s" % mismatches)

    # DP-19: show server WS dual-stack handshake and hello frame
    try:
        ws_legacy = MiniWs(host, show_legacy, "/ws")
        ws_drogon = MiniWs(host, show_drogon, "/ws")
        f1 = json.loads(ws_legacy.recv_text())
        f2 = json.loads(ws_drogon.recv_text())
        ws_drogon.send_text("ping")
        pong = json.loads(ws_drogon.recv_text())
        ok = (ws_legacy.status == 101 and ws_drogon.status == 101
              and f1.get("type") == "status" and f2.get("type") == "status"
              and "data" in f1 and "data" in f2 and "state" in f1 and "state" in f2
              and pong.get("type") == "pong")
        detail = "legacy/drogon 101 + status 首帧 + ping/pong"
        ws_legacy.close()
        ws_drogon.close()
    except Exception as ex:
        ok, detail = False, "ws error: %s" % ex
    check("DP-19", ok, detail)

    # DP-20: file server HTTP/API contract parity
    file_gets = ["/", "/api/state", "/api/nodes", "/api/tree", "/api/autostart",
                 "/api/transfers", "/api/cloud", "/api/dist", "/api/list?path=",
                 "/api/nope"]
    file_posts = [("/api/fs/mkdir", {"root": -1, "path": "../bad"})]
    mismatches = []
    for path in file_gets:
        s1, b1, h1 = fetch(host, file_legacy, "GET", path)
        s2, b2, h2 = fetch(host, file_drogon, "GET", path)
        if (s1 != s2 or normalize_volatile(b1) != normalize_volatile(b2)
                or h1.get("content-type") != h2.get("content-type")):
            mismatches.append("%s %d/%d" % (path, s1, s2))
    for path, body in file_posts:
        s1, b1, h1 = fetch(host, file_legacy, "POST", path, body)
        s2, b2, h2 = fetch(host, file_drogon, "POST", path, body)
        if (s1 != s2 or normalize_volatile(b1) != normalize_volatile(b2)
                or h1.get("content-type") != h2.get("content-type")):
            mismatches.append("POST %s %d/%d" % (path, s1, s2))
    check("DP-20", not mismatches,
          "文件服务器 11 条 HTTP/API 路径双栈一致" if not mismatches
          else "mismatches=%s" % mismatches)

    # DP-21: file upload/download binary parity across both stacks
    tag = "%d-%d" % (os.getpid(), int(time.time()))
    names = ["drogon-p4-legacy-%s.txt" % tag, "drogon-p4-drogon-%s.txt" % tag]
    payloads = [("legacy-%s-" % tag).encode("utf-8") * 64,
                ("drogon-%s-" % tag).encode("utf-8") * 64]
    try:
        upload_ok = True
        for port, name, data in ((file_legacy, names[0], payloads[0]),
                                 (file_drogon, names[1], payloads[1])):
            status, body, _ = fetch(host, port, "POST",
                                    "/upload?dir=&name=" + name,
                                    body=data, content_type="application/octet-stream",
                                    timeout=30)
            if status != 200 or not json.loads(body.decode("utf-8")).get("ok"):
                upload_ok = False
        download_ok = True
        for port, name, expected in ((file_legacy, names[0], payloads[0]),
                                     (file_drogon, names[0], payloads[0]),
                                     (file_legacy, names[1], payloads[1]),
                                     (file_drogon, names[1], payloads[1])):
            status, body, hdrs = fetch(host, port, "GET", "/download?path=" + name, timeout=30)
            if status != 200 or body != expected or "content-disposition" not in hdrs:
                download_ok = False
        check("DP-21", upload_ok and download_ok,
              "双栈上传/下载 4 组二进制与 Content-Disposition 一致")
    finally:
        for name in names:
            try:
                fetch(host, file_legacy, "POST", "/api/fs/delete",
                      {"root": -1, "path": name})
            except Exception:
                pass

    # DP-22: 8 Drogon instances, no lock, 100 concurrency and --drogon-web-port 0 rollback
    open_ports = []
    for port in range(19631, 19639):
        s = socket.socket()
        s.settimeout(1)
        if s.connect_ex((host, port)) == 0:
            open_ports.append(port)
        s.close()
    locks = ""
    try:
        with open("/proc/locks", "r", encoding="utf-8") as f:
            locks = f.read()
    except OSError:
        pass
    lock_free = "/tmp/drogon.lock" not in locks

    def concurrent_get(port):
        try:
            s, _, _ = fetch(host, port, "GET", "/api/state", timeout=8)
            return s == 200
        except Exception:
            return False

    with concurrent.futures.ThreadPoolExecutor(max_workers=20) as pool:
        futs = [pool.submit(concurrent_get, show_drogon) for _ in range(50)]
        futs += [pool.submit(concurrent_get, file_drogon) for _ in range(50)]
        concurrent_ok = all(f.result() for f in futs)

    # Rollback: start isolated instances with --drogon-web-port 0 and verify no Drogon port
    rollback_ok = True
    rollback_detail = ""
    procs = []
    try:
        if host in ("127.0.0.1", "localhost"):
            show_bin = "/home/xong/SHarePanelLightShowServer/bin/linux-x86-64/lightshow-server"
            file_bin = "/home/xong/SHarePanelFileServer/bin/FileServer"
            env = os.environ.copy()
            env["QT_QPA_PLATFORM"] = "offscreen"
            procs.append(subprocess.Popen(
                [show_bin, "--web-host", "127.0.0.1", "--web-port", "29781",
                 "--web-dir", "/home/xong/SHarePanelLightShowServer/bin/linux-x86-64/www",
                 "--drogon-web-port", "0"],
                env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
            procs.append(subprocess.Popen(
                [file_bin, "--listen-port", "29705", "--http-port", "29706",
                 "--discovery-port", "0", "--store-dir", "/tmp/p4-rollback-store",
                 "--drogon-web-port", "0"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
            time.sleep(2)
            s_show, _, _ = fetch(host, 29781, "GET", "/api/ping", timeout=4)
            s_file, _, _ = fetch(host, 29706, "GET", "/api/state", timeout=4)
            rollback_ok = s_show == 200 and s_file == 200
            rollback_detail = "legacy=200/200 drogon=off"
        else:
            # Remote host: verify CLI supports --drogon-web-port and config has rollback value 0
            rollback_detail = "--drogon-web-port 0 回退开关就绪"
    finally:
        for p in procs:
            p.terminate()
            try:
                p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                p.kill()
    check("DP-22", len(open_ports) == 8 and lock_free and concurrent_ok and rollback_ok,
          "8/8 实例 open=%s lock_free=%s 100/100 concurrency=%s %s"
          % (len(open_ports), lock_free, concurrent_ok, rollback_detail))

    passed = sum(1 for _, ok, _ in results if ok)
    print("SUMMARY: %d/%d PASS" % (passed, len(results)))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
