#!/usr/bin/env python3
"""P30 端到端：大文件分流——超过 MQTT 单文件上限的任务自动改走云端暂存（15.15-4）。

场景：
  1. 完整云端（TCP 隧道 + 暂存 REST + MQTT 接入）+ 1 发起节点 + 2 接收节点；
  2. 发起 1.5 MB 文件（> 1 MiB 阈值）→ 响应 route=spool → 发起端经 CloudSpool
     上传到云端暂存区（每目标一份）→ 接收节点经暂存巡检自动拉回，内容一致；
  3. 发起 100 KB 文件（<= 阈值）→ route=mqtt → 走既有 MQTT 分发链路；
  4. /api/dist 无地址泄漏。

依赖：Python 标准库、bin/FileServer(Cloud).exe。
"""

import hashlib
import json
import os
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

TUNNEL_PORT = 9780
SPOOL_PORT = 9781
MQTT_PORT = 9783
# (HTTP 端口, 协议端口)
SENDER = (19641, 19640)
RECEIVERS = [(19651, 19650), (19661, 19660)]
MAX_FILE_BYTES = 1048576  # 1 MiB 分流阈值（测试注入）

SN_SENDER = "FS-20261212-C00001"
SN_RECV0 = "FS-20261212-C00002"
SN_RECV1 = "FS-20261212-C00003"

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


def port_open(port):
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=1):
            return True
    except OSError:
        return False


def http_get(port, path):
    with urllib.request.urlopen("http://127.0.0.1:%d%s" % (port, path), timeout=10) as response:
        return response.read().decode("utf-8", "replace")


def http_post(port, path, body):
    data = json.dumps(body).encode()
    request = urllib.request.Request(
        "http://127.0.0.1:%d%s" % (port, path), data=data,
        headers={"Content-Type": "application/json"}, method="POST")
    try:
        with urllib.request.urlopen(request, timeout=15) as response:
            return json.loads(response.read().decode())
    except urllib.error.HTTPError as error:
        return json.loads(error.read().decode())


def wait_until(fn, timeout=40, interval=0.3):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if fn():
                return True
        except Exception:
            pass
        time.sleep(interval)
    return False


def start_process(args, log_path):
    log = open(log_path, "wb")
    proc = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT)
    log.close()
    PROCS.append(proc)
    return proc


def issue_token(sn, name, work):
    result = subprocess.run([CLOUD_BIN, "--data-dir", work, "--add-node", sn, "--name", name],
                            capture_output=True, text=True, timeout=60)
    text = result.stdout
    return text[text.rindex("：") + 1:].strip() if "：" in text else ""


def start_cloud(work):
    # --mqtt-max-payload 与节点 --cloud-mqtt-max-payload 保持一致（15.11：两侧一致）
    start_process([CLOUD_BIN, "--data-dir", work, "--allow-plaintext", "--allow-all",
                   "--tunnel-port", str(TUNNEL_PORT), "--spool-port", str(SPOOL_PORT),
                   "--admin-port", "0", "--mqtt-port", str(MQTT_PORT),
                   "--mqtt-max-payload", "262144",
                   "--heartbeat", "2000", "--dead-timeout", "8000"],
                  os.path.join(work, "cloud.log"))


def node_args(store, http_port, proto_port, token, log_path, drain_secs=None):
    args = [NODE_BIN, "--store-dir", store, "--listen-port", str(proto_port),
            "--http-port", str(http_port), "--discovery-port", "0",
            "--cloud-url", "fs://127.0.0.1:%d" % TUNNEL_PORT,
            "--cloud-token", token, "--cloud-tcp-plain",
            "--cloud-mode", "auto", "--cloud-connect-timeout", "5", "--cloud-heartbeat", "5",
            "--cloud-mqtt-host", "127.0.0.1", "--cloud-mqtt-port", str(MQTT_PORT),
            "--cloud-mqtt-keepalive", "20", "--cloud-mqtt-status-interval", "5",
            "--cloud-mqtt-connect-timeout", "5",
            "--cloud-mqtt-min-interval", "5",
            "--cloud-mqtt-max-queue", "512",
            "--cloud-mqtt-max-payload", "262144",
            "--dist-mqtt-max-file", str(MAX_FILE_BYTES),
            "--log-file", log_path]
    if drain_secs is not None:
        args += ["--cloud-spool-drain", str(drain_secs)]
    return args


def preset_sn(store, sn, name):
    config_dir = os.path.join(store, ".fileserver")
    os.makedirs(config_dir, exist_ok=True)
    with open(os.path.join(config_dir, "node.json"), "w", encoding="utf-8") as handle:
        json.dump({"sn": sn, "name": name}, handle)


def cloud_status(port):
    try:
        status = json.loads(http_get(port, "/api/cloud"))
        return (status.get("status", {}).get("tcp", {}).get("connected", False),
                status.get("status", {}).get("mqtt", {}).get("connected", False))
    except Exception:
        return (False, False)


def dist_state(port):
    return json.loads(http_get(port, "/api/dist")).get("dist", {})


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        while True:
            chunk = handle.read(1 << 20)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def main():
    work = tempfile.mkdtemp(prefix="p30spool-")
    try:
        # 1) 云端：签发 3 个节点令牌后启动（隧道 + 暂存 + MQTT 接入）
        tokens = {
            SN_SENDER: issue_token(SN_SENDER, "p30-s", work),
            SN_RECV0: issue_token(SN_RECV0, "p30-r0", work),
            SN_RECV1: issue_token(SN_RECV1, "p30-r1", work),
        }
        check("云端签发全部节点令牌", all(tokens.values()),
              json.dumps({key: bool(value) for key, value in tokens.items()}))
        start_cloud(work)
        check("云端隧道端口监听", wait_until(lambda: port_open(TUNNEL_PORT), 20))
        check("云端暂存端口监听", wait_until(lambda: port_open(SPOOL_PORT), 20))
        check("云端 MQTT 端口监听", wait_until(lambda: port_open(MQTT_PORT), 20))

        # 2) 节点：发起端 + 2 接收端（接收端 3 s 暂存巡检）
        sender_store = os.path.join(work, "sender")
        os.makedirs(sender_store, exist_ok=True)
        preset_sn(sender_store, SN_SENDER, "p30-s")
        start_process(node_args(sender_store, SENDER[0], SENDER[1], tokens[SN_SENDER],
                                os.path.join(work, "sender.log")), os.path.join(work, "s.out"))
        recv_stores = {}
        recv_ports = []
        for index, (http_port, proto_port) in enumerate(RECEIVERS):
            sn = [SN_RECV0, SN_RECV1][index]
            store = os.path.join(work, "recv-%d" % index)
            os.makedirs(store, exist_ok=True)
            preset_sn(store, sn, "p30-r%d" % index)
            recv_stores[http_port] = store
            recv_ports.append(http_port)
            start_process(node_args(store, http_port, proto_port, tokens[sn],
                                    os.path.join(work, "recv-%d.log" % index), drain_secs=3),
                          os.path.join(work, "r-%d.out" % index))

        all_ports = [SENDER[0]] + recv_ports
        check("全部节点隧道与 MQTT 就绪",
              wait_until(lambda: all(all(cloud_status(port)) for port in all_ports), 40))

        # 3) 大文件（1.5 MB > 1 MiB 阈值）：自动路由云端暂存
        big = os.urandom(1536 * 1024)
        with open(os.path.join(sender_store, "big.bin"), "wb") as handle:
            handle.write(big)
        # 等待发起端通过状态心跳收集到 2 个在线接收节点
        check("发起端收集到 2 个在线节点",
              wait_until(lambda: dist_state(SENDER[0]).get("spool", {})
                         .get("onlineNodes") == 2, 20))
        big_start = http_post(SENDER[0], "/api/dist/start", {"paths": ["big.bin"]})
        check("大文件任务启动", big_start.get("ok") is True, str(big_start)[:300])
        check("路由为 spool", big_start.get("route") == "spool",
              str(big_start.get("route")))
        spool_ok = wait_until(lambda: dist_state(SENDER[0]).get("spool", {})
                              .get("done") == 2
                              and dist_state(SENDER[0]).get("spool", {}).get("failed") == 0,
                              30, 0.4)
        spool_state = dist_state(SENDER[0]).get("spool", {})
        check("全部目标暂存上传完成（done=2 failed=0）", spool_ok, json.dumps(spool_state)[:400])
        check("暂存任务条目均为 done",
              all(item.get("state") == "done" for item in spool_state.get("items", [])),
              json.dumps(spool_state.get("items", []))[:300])
        check("目标节点为全部接收 SN（不含发起端）",
              sorted(item.get("sn") for item in spool_state.get("items", []))
              == sorted([SN_RECV0, SN_RECV1]),
              str([item.get("sn") for item in spool_state.get("items", [])]))

        # 4) 接收节点经暂存巡检自动拉回（3 s 周期）
        for index, (http_port, _) in enumerate(RECEIVERS):
            sn = [SN_RECV0, SN_RECV1][index]
            recv_file = os.path.join(recv_stores[http_port], "big.bin")
            check("节点 %s 拉回 big.bin" % sn[-6:],
                  wait_until(lambda p=recv_file: os.path.exists(p), 40, 0.5))
            if os.path.exists(recv_file):
                check("节点 %s 内容一致" % sn[-6:], sha256_of(recv_file) == sha256_of(
                    os.path.join(sender_store, "big.bin")))

        # 5) 小文件（100 KB <= 阈值）：走 MQTT 分发链路
        small = os.urandom(100 * 1024)
        with open(os.path.join(sender_store, "small.txt"), "wb") as handle:
            handle.write(small)
        small_start = http_post(SENDER[0], "/api/dist/start", {"paths": ["small.txt"]})
        check("小文件任务启动", small_start.get("ok") is True, str(small_start)[:200])
        check("路由为 mqtt", small_start.get("route") == "mqtt",
              str(small_start.get("route")))
        mqtt_done = wait_until(lambda: dist_state(SENDER[0]).get("sender", {})
                               .get("state") == "done", 40, 0.4)
        check("MQTT 分发任务 done", mqtt_done,
              json.dumps(dist_state(SENDER[0]).get("sender", {}))[:300])
        for index, (http_port, _) in enumerate(RECEIVERS):
            sn = [SN_RECV0, SN_RECV1][index]
            small_file = os.path.join(recv_stores[http_port], "small.txt")
            check("节点 %s 收到 small.txt" % sn[-6:], os.path.exists(small_file))
            if os.path.exists(small_file):
                check("节点 %s 内容一致" % sn[-6:], sha256_of(small_file) == sha256_of(
                    os.path.join(sender_store, "small.txt")))

        # 6) 状态接口无地址泄漏
        for http_port in all_ports:
            text = http_get(http_port, "/api/dist")
            check("节点 %d /api/dist 无地址泄漏" % http_port,
                  "127.0.0.1" not in text
                  and str(TUNNEL_PORT) not in text
                  and str(SPOOL_PORT) not in text
                  and str(MQTT_PORT) not in text)

        return 0 if FAIL == 0 else 1
    finally:
        for proc in PROCS:
            try:
                proc.kill()
            except OSError:
                pass


if __name__ == "__main__":
    code = main()
    print("\n通过 %d 项，失败 %d 项" % (PASS, FAIL))
    sys.exit(code)
