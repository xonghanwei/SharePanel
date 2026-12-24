#!/usr/bin/env python3
"""接入服务器客户端连接监控页与超级管理员控制台入口回归测试。

验证：
  AC-08 首个页面无需登录即可查看在线客户端连接时间/IP/MAC/ID(GUID)/账号
  AC-09 标题栏右侧嵌入「SharePanel 超级管理员控制台」入口
  AC-10 /super/ 未登录显示登录页，登录后提供超级管理员控制台并保留返回入口
  AC-11 /api/clients 无需登录返回连接时间、IP、MAC、账号、GUID 等字段
  AC-12 局域网客户端真实 IP 与 ARP MAC 正确展示
"""
import argparse
import http.cookiejar
import json
import socket
import struct
import time
import urllib.error
import urllib.request

MAGIC = b"SPGROUP1\n"


class Client:
    def __init__(self, base):
        self.base = base.rstrip("/")
        self.jar = http.cookiejar.CookieJar()
        self.opener = urllib.request.build_opener(
            urllib.request.HTTPCookieProcessor(self.jar))

    def request(self, method, path, body=None):
        data = None
        headers = {"Accept": "application/json"}
        if body is not None:
            data = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"
        req = urllib.request.Request(self.base + path, data=data,
                                     headers=headers, method=method)
        try:
            with self.opener.open(req, timeout=10) as resp:
                raw = resp.read()
                return resp.status, raw.decode("utf-8", errors="replace")
        except urllib.error.HTTPError as exc:
            return exc.code, exc.read().decode("utf-8", errors="replace")


def frame(sock, obj, timeout=5.0):
    payload = MAGIC + json.dumps(obj, separators=(",", ":")).encode("utf-8")
    sock.sendall(struct.pack(">I", len(payload)) + payload)
    head = b""
    while len(head) < 4:
        chunk = sock.recv(4 - len(head))
        if not chunk:
            return None
        head += chunk
    size = struct.unpack(">I", head)[0]
    body = b""
    while len(body) < size:
        chunk = sock.recv(size - len(body))
        if not chunk:
            break
        body += chunk
    return json.loads(body[len(MAGIC):].decode("utf-8")) if body.startswith(MAGIC) else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.1.13")
    ap.add_argument("--port", type=int, default=18080)
    ap.add_argument("--tcp-port", type=int, default=19600)
    ap.add_argument("--account", default="admin")
    ap.add_argument("--password", default="admin")
    ap.add_argument("--client-account", default="rk3576-client")
    ap.add_argument("--client-password", default="rk3576-secret")
    ap.add_argument("--client-guid", default="guid-rk3576-client")
    ap.add_argument("--client-name", default="RK3576Client")
    ap.add_argument("--skip-live-client", action="store_true")
    args = ap.parse_args()

    c = Client("http://%s:%d" % (args.host, args.port))
    results = []

    def check(case, ok, detail=""):
        results.append((case, bool(ok), detail))
        print("%s %-6s %s" % ("PASS" if ok else "FAIL", case, detail))

    code, main_page = c.request("GET", "/")
    columns = ["连接时间", "<th>IP</th>", "<th>MAC</th>", "ID (GUID)", "<th>账号</th>"]
    check("AC-08", code == 200 and "客户端连接监控" in main_page
          and all(col in main_page for col in columns)
          and "分组管理" not in main_page and "运行日志" not in main_page,
          "public first page (no login) columns=%s" % all(col in main_page for col in columns))
    code, public_clients = c.request("GET", "/api/clients")
    check("AC-08", code == 200 and json.loads(public_clients).get("ok") is True,
          "public /api/clients without login -> HTTP %s" % code)
    code, protected_state = c.request("GET", "/api/state")
    check("AC-08", code == 401, "management /api/state without login -> HTTP %s" % code)
    check("AC-09", "SharePanel 超级管理员控制台" in main_page
          and 'href="/super/"' in main_page,
          "header right super admin console entry present")

    code, login_page = c.request("GET", "/super/")
    check("AC-10", code == 200 and "超级管理员登录" in login_page
          and "分组管理" not in login_page,
          "unauthenticated /super/ shows login page")
    code, login = c.request("POST", "/api/login",
                            {"account": args.account, "password": args.password})
    check("AC-10", code == 200 and json.loads(login).get("ok") is True,
          "super admin login -> HTTP %s" % code)
    code, super_page = c.request("GET", "/super/")
    check("AC-10", code == 200 and "SharePanel 超级管理员控制台" in super_page
          and "分组管理" in super_page and "客户端账号管理" in super_page
          and 'href="/"' in super_page and "运行日志" not in super_page,
          "super admin console with back entry -> HTTP %s" % code)

    if not args.skip_live_client:
        sock = socket.create_connection((args.host, args.tcp_port), timeout=5)
        join = frame(sock, {
            "kind": "group.auth.req",
            "requestId": 1,
            "account": args.client_account,
            "password": args.client_password,
            "guid": args.client_guid,
            "name": args.client_name,
        })
        check("AC-11", bool(join and join.get("ok")),
              "live client auth ok=%s" % (join or {}).get("ok"))
        try:
            client = None
            for _ in range(15):
                _, body = c.request("GET", "/api/clients")
                clients = json.loads(body).get("clients", [])
                client = next((x for x in clients if x.get("guid") == args.client_guid), None)
                if client:
                    break
                time.sleep(0.2)
            needed = {"guid", "account", "ip", "mac", "connectedAt",
                      "connectedAtUs", "onlineSeconds", "lastSeen"}
            check("AC-11", bool(client) and needed.issubset(set(client.keys()))
                  and bool(client.get("connectedAt")) and bool(client.get("account")),
                  json.dumps(client, ensure_ascii=False) if client else "client not listed")
            local_ip = None
            probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            try:
                probe.connect((args.host, args.tcp_port))
                local_ip = probe.getsockname()[0]
            finally:
                probe.close()
            same_ip = bool(client) and client.get("ip") == local_ip
            local_peer = local_ip in ("127.0.0.1", "::1", args.host,
                                     socket.gethostbyname(socket.gethostname()))
            check("AC-12", same_ip and (local_peer or bool(client.get("mac"))),
                  "ip=%s mac=%s local=%s" % ((client or {}).get("ip"),
                                              (client or {}).get("mac"), local_ip))
        finally:
            sock.close()

    failed = [r for r in results if not r[1]]
    print("\nTOTAL %d/%d PASS" % (len(results) - len(failed), len(results)))
    return 0 if not failed else 1


if __name__ == "__main__":
    raise SystemExit(main())
