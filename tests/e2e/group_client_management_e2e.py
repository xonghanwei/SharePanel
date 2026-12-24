#!/usr/bin/env python3
"""分组通讯转接服务器：按分组的客户端连接状态与重启操作回归测试。

仅使用生产环境的 19612（Web）/ 19621（1003 分组接入端口），
临时连接使用已存在的 group-client 账号，测试结束立即断开，不改动生产配置。
"""
import argparse
import json
import socket
import struct
import time
import urllib.error
import urllib.request

MAGIC = b"SPGROUP1\n"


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
    if not body.startswith(MAGIC):
        return None
    return json.loads(body[len(MAGIC):].decode("utf-8"))


def get_json(port, path):
    try:
        with urllib.request.urlopen(
            "http://127.0.0.1:%d%s" % (port, path), timeout=5
        ) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        raw = exc.read().decode("utf-8", errors="replace")
        try:
            return exc.code, json.loads(raw)
        except ValueError:
            return exc.code, raw


def post_json(port, path, obj):
    request = urllib.request.Request(
        "http://127.0.0.1:%d%s" % (port, path),
        data=json.dumps(obj).encode("utf-8"),
        headers={"Content-Type": "application/json"},
    )
    try:
        with urllib.request.urlopen(request, timeout=5) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        return exc.code, json.loads(exc.read().decode("utf-8"))


def get_text(port, path):
    with urllib.request.urlopen(
        "http://127.0.0.1:%d%s" % (port, path), timeout=5
    ) as resp:
        return resp.status, resp.read().decode("utf-8", errors="replace")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--web-port", type=int, default=19612)
    parser.add_argument("--client-port", type=int, default=19621)
    parser.add_argument("--group-id", type=int, default=1003)
    parser.add_argument("--guid", default="guid-group-client")
    parser.add_argument("--token", default="group-gs-token")
    args = parser.parse_args()

    results = []

    def check(case, name, ok, detail=""):
        results.append((case, name, bool(ok), detail))
        print("%s | %s | %s | %s" % (
            case, name, "PASS" if ok else "FAIL", detail))

    with socket.create_connection(("127.0.0.1", args.client_port), timeout=5) as sock:
        join1 = frame(sock, {
            "kind": "group.join.req",
            "requestId": 1,
            "guid": args.guid,
            "name": "group-client",
            "token": args.token,
        })
        check("GC-01", "客户端加入分组并鉴权通过",
              bool(join1 and join1.get("ok")), str(join1))

        clients = []
        for _ in range(15):
            status, body = get_json(args.web_port, "/api/clients")
            clients = next(
                (g["clients"] for g in body.get("groups", [])
                 if g["groupId"] == args.group_id), []
            )
            if clients:
                break
            time.sleep(0.2)
        first = next((c for c in clients if c["guid"] == args.guid), None)
        expected = ["connectedAt", "connectedAtUs", "lastSeen", "onlineSeconds",
                    "online", "connectionId", "canRestart", "roleName"]
        check("GC-02", "按分组显示客户端连接时间/在线状态/时长",
              bool(first) and first.get("online") and first.get("canRestart") and
              all(key in first for key in expected),
              json.dumps(first, ensure_ascii=False) if first else "client not listed")

        status, restart = post_json(args.web_port, "/api/client/restart", {
            "groupId": args.group_id, "guid": args.guid,
            "reason": "e2e regression",
        })
        check("GC-03", "Web 操作下发客户端重启指令",
              status == 200 and restart.get("ok") is True,
              str(restart))

        sock.settimeout(4)
        closed = sock.recv(16) == b""
        check("GC-04", "重启使旧 TCP 连接断开", closed,
              "socket closed" if closed else "socket still open")

    for _ in range(15):
        _, body = get_json(args.web_port, "/api/clients")
        remaining = next(
            (g["clients"] for g in body.get("groups", [])
             if g["groupId"] == args.group_id), []
        )
        if not any(c["guid"] == args.guid for c in remaining):
            break
        time.sleep(0.2)
    check("GC-05", "重启后在线列表先清除离线会话",
          not any(c["guid"] == args.guid for c in remaining), str(remaining))

    with socket.create_connection(("127.0.0.1", args.client_port), timeout=5) as sock2:
        join2 = frame(sock2, {
            "kind": "group.join.req",
            "requestId": 2,
            "guid": args.guid,
            "name": "group-client",
            "token": args.token,
        })
        check("GC-06", "客户端自动重连成功",
              bool(join2 and join2.get("ok")), str(join2))
        clients2 = []
        for _ in range(15):
            _, body = get_json(args.web_port, "/api/clients")
            clients2 = next(
                (g["clients"] for g in body.get("groups", [])
                 if g["groupId"] == args.group_id), []
            )
            if clients2:
                break
            time.sleep(0.2)
        second = next((c for c in clients2 if c["guid"] == args.guid), None)
        check("GC-07", "重连后连接 ID 与连接时间刷新",
              bool(second) and second.get("connectionId") != first.get("connectionId")
              and second.get("connectedAtUs") > first.get("connectedAtUs"),
              json.dumps(second, ensure_ascii=False) if second else "client not listed")

        status, missing = post_json(args.web_port, "/api/client/restart", {
            "groupId": args.group_id, "guid": "guid-not-exist",
        })
        check("GC-08", "不存在的客户端重启返回 404",
              status == 404 and missing.get("ok") is False, str(missing))
        status, invalid = post_json(args.web_port, "/api/client/restart", {
            "groupId": args.group_id, "guid": "",
        })
        check("GC-09", "缺少 guid 的重启请求返回 400",
              status == 400 and invalid.get("ok") is False, str(invalid))

    status, _ = get_json(args.web_port, "/api/logs")
    check("GC-10", "分组服务器不提供 /api/logs", status == 404, "status=%d" % status)
    _, page = get_text(args.web_port, "/")
    check("GC-11", "页面保留分组详情卡片与客户端信息卡片且无日志面板",
          "分组详情与运行状态" in page and "客户端信息" in page
          and "/api/client/restart" in page and "日志查看" not in page,
          "page markers ok")

    total = sum(1 for r in results if r[2])
    print("SUMMARY %d/%d PASS" % (total, len(results)))
    return 0 if total == len(results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
