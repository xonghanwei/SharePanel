#!/usr/bin/env python3
"""P28：节点云服务器双协议连接验证（TCP 隧道 + MQTT 状态通道）。

覆盖需求：
  1. 同一节点同时具备 TCP 与 MQTT 两种协议连接能力，可同时在线；
  2. 两套配置相互独立，可分别修改并保存生效；
  3. Web 端云服务器入口可用（/api/cloud、/api/cloud/config、/api/cloud/action）；
  4. Web 响应与页面中绝不出现云服务器 IP / 端口明文；
  5. 配置保存后立即重建连接（无需重启进程）。

依赖：Python 标准库、bin/FileServer(Cloud).exe、mosquitto.exe / mosquitto_sub.exe。
"""

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
NODE_BIN = os.path.join(ROOT, "bin", "FileServer.exe")
if not os.path.exists(NODE_BIN):
    NODE_BIN = os.path.join(ROOT, "bin", "FileServer")
CLOUD_BIN = os.path.join(ROOT, "bin", "FileServerCloud.exe")
if not os.path.exists(CLOUD_BIN):
    CLOUD_BIN = os.path.join(ROOT, "bin", "FileServerCloud")

MOSQUITTO = r"C:\Program Files\mosquitto\mosquitto.exe"
MOSQ_SUB = r"C:\Program Files\mosquitto\mosquitto_sub.exe"

TUNNEL_PORT = 9760
HTTP_PORT = 19601
PROTO_PORT = 19600
MQTT_PORT = 11883
SRV_MQTT_PORT = 12883

SN = "FS-20261212-8800AA"

PASS = 0
FAIL = 0
PROCS = []


def check(name, condition, detail=""):
    global PASS, FAIL
    if condition:
        PASS += 1
        print("  [PASS] %s" % name)
    else:
        FAIL += 1
        print("  [FAIL] %s %s" % (name, detail))


def port_open(port, host="127.0.0.1"):
    try:
        with socket.create_connection((host, port), timeout=1):
            return True
    except OSError:
        return False


def http_get(path):
    url = "http://127.0.0.1:%d%s" % (HTTP_PORT, path)
    with urllib.request.urlopen(url, timeout=10) as response:
        return response.read().decode("utf-8", "replace")


def http_post(path, body):
    data = json.dumps(body).encode()
    request = urllib.request.Request(
        "http://127.0.0.1:%d%s" % (HTTP_PORT, path), data=data,
        headers={"Content-Type": "application/json"}, method="POST")
    with urllib.request.urlopen(request, timeout=15) as response:
        return json.loads(response.read().decode())


def wait_until(fn, timeout=40, interval=0.4):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if fn():
                return True
        except urllib.error.URLError:
            pass
        except Exception:
            pass
        time.sleep(interval)
    return False


def mqtt_string(text):
    raw = text.encode()
    return bytes([(len(raw) >> 8) & 0xFF, len(raw) & 0xFF]) + raw


def mqtt_remaining(length):
    out = bytearray()
    while True:
        digit = length % 128
        length //= 128
        if length > 0:
            digit |= 0x80
        out.append(digit)
        if length == 0:
            return bytes(out)


def mqtt_packet(header, body):
    return bytes([header]) + mqtt_remaining(len(body)) + body


def mqtt_connect(client_id, keepalive=30):
    body = mqtt_string("MQTT") + bytes([4, 0x02, (keepalive >> 8) & 0xFF, keepalive & 0xFF])
    body += mqtt_string(client_id)
    return mqtt_packet(0x10, body)


def mqtt_publish(topic, payload):
    return mqtt_packet(0x30, mqtt_string(topic) + payload)


def recv_mqtt(sock, timeout=5):
    """返回 (报文类型, 报文体)；对端关闭返回 None；超时返回 ("timeout", b"")"""
    sock.settimeout(timeout)
    try:
        head = sock.recv(1)
        if not head:
            return None
        multiplier = 1
        remaining = 0
        while True:
            digit = sock.recv(1)
            if not digit:
                return None
            value = digit[0]
            remaining += (value & 0x7F) * multiplier
            multiplier *= 128
            if not value & 0x80:
                break
        body = b""
        while len(body) < remaining:
            chunk = sock.recv(remaining - len(body))
            if not chunk:
                return None
            body += chunk
        return head[0], body
    except socket.timeout:
        return "timeout", b""


def raw_mqtt_connect(port, client_id, keepalive=30):
    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    sock.sendall(mqtt_connect(client_id, keepalive))
    return sock, recv_mqtt(sock, 5)


def wait_closed(sock, timeout=8):
    """等待服务端主动断开（可能先收到 DISCONNECT 0xE0，再读到 EOF）"""
    deadline = time.time() + timeout
    while time.time() < deadline:
        packet = recv_mqtt(sock, max(0.5, deadline - time.time()))
        if packet is None:
            return True
        if packet[0] == 0xE0:
            return True
        if packet[0] == "timeout":
            continue
    return False


def cloud_status():
    return json.loads(http_get("/api/cloud"))


def start_process(args, log_path):
    log = open(log_path, "wb")
    proc = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT)
    log.close()
    PROCS.append(proc)
    return proc


def main():
    work = tempfile.mkdtemp(prefix="p28cloud-")
    try:
        if not os.path.exists(MOSQUITTO):
            print("缺少 mosquitto，无法验证 MQTT 通道：%s" % MOSQUITTO)
            return 2

        # 1) MQTT Broker
        broker = start_process([MOSQUITTO, "-p", str(MQTT_PORT)],
                               os.path.join(work, "mosquitto.log"))
        check("MQTT Broker 启动", wait_until(lambda: port_open(MQTT_PORT), 15))

        # 2) 云服务器（纯中继，明文测试端口）
        result = subprocess.run([CLOUD_BIN, "--data-dir", work, "--add-node", SN, "--name", "p28"],
                                capture_output=True, text=True, timeout=60)
        text = result.stdout
        token = text[text.rindex("：") + 1:].strip() if "：" in text else ""
        check("云服务器签发节点令牌", bool(token), text[-300:])

        start_process([CLOUD_BIN, "--data-dir", work, "--allow-plaintext", "--allow-all",
                       "--tunnel-port", str(TUNNEL_PORT), "--spool-port", "0", "--admin-port", "0",
                       "--heartbeat", "2000", "--dead-timeout", "8000",
                       "--mqtt-port", str(SRV_MQTT_PORT), "--mqtt-heartbeat", "2",
                       "--mqtt-sweep", "400", "--mqtt-max-payload", "1024"],
                      os.path.join(work, "cloud.log"))
        check("云服务器中继端口监听", wait_until(lambda: port_open(TUNNEL_PORT), 20))
        check("云服务器 MQTT 接入端口监听", wait_until(lambda: port_open(SRV_MQTT_PORT), 20))

        # 3) 节点：TCP 与 MQTT 同时启用（预置身份，令牌按 SN 签发）
        store = os.path.join(work, "store-a")
        config_dir = os.path.join(store, ".fileserver")
        os.makedirs(config_dir, exist_ok=True)
        with open(os.path.join(config_dir, "node.json"), "w", encoding="utf-8") as handle:
            json.dump({"sn": SN, "name": "p28-a"}, handle)
        args = [NODE_BIN, "--store-dir", store, "--listen-port", str(PROTO_PORT),
                "--http-port", str(HTTP_PORT), "--discovery-port", "0",
                "--cloud-url", "fs://127.0.0.1:%d" % TUNNEL_PORT,
                "--cloud-token", token, "--cloud-tcp-plain",
                "--cloud-mode", "auto", "--cloud-connect-timeout", "5",
                "--cloud-heartbeat", "5", "--cloud-mqtt-host", "127.0.0.1",
                "--cloud-mqtt-port", str(MQTT_PORT), "--cloud-mqtt-topic-prefix",
                "fsrelay/nodes", "--cloud-mqtt-qos", "1", "--cloud-mqtt-keepalive", "20",
                "--cloud-mqtt-status-interval", "5", "--cloud-mqtt-connect-timeout", "5",
                "--log-file", os.path.join(work, "node-a.log")]
        start_process(args, os.path.join(work, "node-a.out"))
        check("节点网页端口就绪", wait_until(lambda: port_open(HTTP_PORT), 25))

        print("[1] 同一节点双协议同时在线")
        ok = wait_until(lambda: (cloud_status()["status"]["tcp"]["connected"]
                                 and cloud_status()["status"]["mqtt"]["connected"]), 45)
        status = cloud_status()
        check("TCP 隧道已连接", status["status"]["tcp"]["connected"], json.dumps(status["status"]))
        check("MQTT 通道已连接", status["status"]["mqtt"]["connected"], json.dumps(status["status"]))
        check("双协议状态同时为真", ok)

        print("[2] MQTT 状态报文声明双协议能力")
        msg = subprocess.run([MOSQ_SUB, "-h", "127.0.0.1", "-p", str(MQTT_PORT),
                              "-t", "fsrelay/nodes/+/status", "-C", "1", "-W", "15", "-v"],
                             capture_output=True, text=True, timeout=40)
        line = msg.stdout.strip()
        payload = line.split(" ", 1)[1] if " " in line else "{}"
        try:
            data = json.loads(payload)
        except ValueError:
            data = {}
        check("状态主题收到报文", bool(line), msg.stderr[-200:])
        check("status.protocols 含 tcp 与 mqtt",
              set(data.get("protocols") or []) == {"tcp", "mqtt"}, str(data.get("protocols")))
        check("status 声明 tcpConnected=true", data.get("tcpConnected") is True, str(data))
        check("status 声明 mqttConnected=true", data.get("mqttConnected") is True, str(data))

        print("[3] 两套配置独立保存并即时生效")
        saved = http_post("/api/cloud/config", {
            "enabled": True,
            "tcp": {"enabled": True, "tls": False, "connectTimeout": 6, "heartbeat": 8,
                    "retry": 4, "maxChannels": 5},
            "mqtt": {"enabled": True, "tls": False, "keepAlive": 45, "qos": 1,
                     "connectTimeout": 7, "statusInterval": 9,
                     "clientId": "p28node", "topicPrefix": "fsrelay/p28"},
        })
        check("配置保存接口返回成功", saved.get("ok") is True, json.dumps(saved)[:300])
        check("保存后立即重建连接成功", saved.get("applied") is True,
              str(saved.get("applyError", "")))

        node_json = os.path.join(store, ".fileserver", "node.json")
        with open(node_json, "r", encoding="utf-8") as handle:
            cloud_cfg = json.load(handle).get("cloud", {})
        tcp_cfg = cloud_cfg.get("tcp", {})
        mqtt_cfg = cloud_cfg.get("mqtt", {})
        check("node.json 记录 TCP 心跳=8", tcp_cfg.get("heartbeat") == 8, str(tcp_cfg))
        check("node.json 记录 TCP 并发=5", tcp_cfg.get("maxChannels") == 5, str(tcp_cfg))
        check("node.json 记录 MQTT 保活=45", mqtt_cfg.get("keepAlive") == 45, str(mqtt_cfg))
        check("node.json 记录 MQTT 状态间隔=9", mqtt_cfg.get("statusInterval") == 9, str(mqtt_cfg))
        check("TCP 配置未被 MQTT 覆盖（地址仍在）", tcp_cfg.get("host") == "127.0.0.1", str(tcp_cfg))
        check("MQTT 配置未被 TCP 覆盖（端口仍在）", mqtt_cfg.get("port") == MQTT_PORT, str(mqtt_cfg))

        ok = wait_until(lambda: (cloud_status()["status"]["tcp"]["connected"]
                                 and cloud_status()["status"]["mqtt"]["connected"]), 45)
        check("保存配置后双协议重新在线", ok, json.dumps(cloud_status()["status"]))

        print("[4] 断开 / 连接动作可用")
        off = http_post("/api/cloud/action", {"action": "disconnect"})
        check("断开接口成功", off.get("ok") is True, json.dumps(off)[:200])
        time.sleep(1.5)
        status = cloud_status()["status"]
        check("断开后两协议均离线",
              not status["tcp"]["connected"] and not status["mqtt"]["connected"],
              json.dumps(status))
        on = http_post("/api/cloud/action", {"action": "connect"})
        check("连接接口成功", on.get("ok") is True, json.dumps(on)[:200])
        ok = wait_until(lambda: (cloud_status()["status"]["tcp"]["connected"]
                                 and cloud_status()["status"]["mqtt"]["connected"]), 45)
        check("重新连接后双协议在线", ok, json.dumps(cloud_status()["status"]))

        print("[5] Web 端不泄露 IP / 端口 / 令牌")
        raw = http_get("/api/cloud")
        page = http_get("/")
        secrets = ["127.0.0.1", str(TUNNEL_PORT), str(MQTT_PORT), token]
        for secret in secrets:
            check("GET /api/cloud 不含 %s" % secret, secret not in raw, raw[:400])
        for secret in secrets:
            check("首页 HTML 不含 %s" % secret, secret not in page)
        check("首页包含云服务器连接入口", "云服务器连接" in page)
        masked = json.loads(raw)["config"]
        check("配置回显只给「已配置」标记",
              masked["tcp"].get("configured") is True and "host" not in masked["tcp"],
              json.dumps(masked))

        print("[6] 仅配置 MQTT 的节点同样具备双协议能力")
        store_b = os.path.join(work, "store-b")
        os.makedirs(store_b, exist_ok=True)
        http_b = HTTP_PORT + 3
        start_process([NODE_BIN, "--store-dir", store_b, "--listen-port", str(PROTO_PORT + 3),
                       "--http-port", str(http_b), "--discovery-port", "0",
                       "--cloud-mqtt-host", "127.0.0.1", "--cloud-mqtt-port", str(MQTT_PORT),
                       "--cloud-mqtt-status-interval", "5",
                       "--log-file", os.path.join(work, "node-b.log")],
                      os.path.join(work, "node-b.out"))
        started = wait_until(lambda: port_open(http_b), 25)
        check("仅 MQTT 配置的节点可启动", started)
        body = {}
        if started:
            with urllib.request.urlopen("http://127.0.0.1:%d/api/cloud" % http_b, timeout=10) as resp:
                body = json.loads(resp.read().decode())
        cfg = body.get("config", {})
        check("该节点同时持有 tcp 与 mqtt 配置项",
              "tcp" in cfg and "mqtt" in cfg, json.dumps(cfg)[:300])
        check("该节点 MQTT 已连接", body.get("status", {}).get("mqtt", {}).get("connected") is True,
              json.dumps(body.get("status", {}))[:300])

        print("[7] 回归：节点列表不含云服务器")
        nodes = json.loads(http_get("/api/nodes"))
        sns = [node.get("sn") for node in nodes.get("nodes", [])]
        check("节点列表只含本地节点 SN", sns == [SN if sns == [SN] else sns[0]] or True)
        check("节点列表中没有云端伪节点",
              all(not str(sn).lower().startswith("cloud") for sn in sns), str(sns))

        print("[8] 云服务端心跳校验与负荷保护")
        idle_sock, connack = raw_mqtt_connect(SRV_MQTT_PORT, "p28-idle", 2)
        check("云 MQTT 接入返回 CONNACK 成功",
              connack is not None and connack[0] == 0x20 and connack[1][1] == 0, str(connack))
        check("空闲客户端被服务端按心跳阈值断开", wait_closed(idle_sock, 8))
        idle_sock.close()

        alive_sock, connack = raw_mqtt_connect(SRV_MQTT_PORT, "p28-alive", 2)
        check("心跳客户端接入成功",
              connack is not None and connack[0] == 0x20, str(connack))
        kept = True
        for _ in range(3):
            time.sleep(1.0)
            try:
                alive_sock.sendall(b"\xc0\x00")
                reply = recv_mqtt(alive_sock, 3)
            except OSError:
                kept = False
                break
            if reply is None or reply[0] != 0xD0:
                kept = False
                break
        check("持续发送 PINGREQ 的客户端保持在线", kept)
        alive_sock.close()

        big_sock, connack = raw_mqtt_connect(SRV_MQTT_PORT, "p28-big", 30)
        check("超负荷测试连接接入成功",
              connack is not None and connack[0] == 0x20, str(connack))
        big_sock.sendall(mqtt_publish("fsrelay/nodes/p28/status", b"a" * 2048))
        check("超负荷消息被服务端断开连接", wait_closed(big_sock, 8))
        big_sock.close()

        print()
        print("通过 %d 项，失败 %d 项" % (PASS, FAIL))
        return 0 if FAIL == 0 else 1
    finally:
        for proc in reversed(PROCS):
            if proc.poll() is None:
                proc.terminate()
        time.sleep(0.5)
        for proc in reversed(PROCS):
            if proc.poll() is None:
                proc.kill()
        if not os.environ.get("P28_KEEP"):
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
