#!/usr/bin/env python3
"""P29 端到端：MQTT 多节点文件分发全链路（第 15 章）。

覆盖：
  1. 1 个发起节点 + 3 个接收节点，经 MQTT broker 完成 announce/chunk/control 全流程；
  2. 接收端 SHA-256 校验通过后原子提交，内容与源文件一致；
  3. 发起端收集全部 ack 后任务进入 done；
  4. /api/dist 响应不含 broker 地址与端口明文；
  5. 取消任务：接收端清理 .part，不产生半文件；
  6. 越界路径在发起端被拒绝。

依赖：Python 标准库、bin/FileServer.exe、mosquitto.exe。
"""

import hashlib
import json
import os
import random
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

MOSQUITTO = r"C:\Program Files\mosquitto\mosquitto.exe"
MOSQ_SUB = r"C:\Program Files\mosquitto\mosquitto_sub.exe"

BROKER_PORT = 11983
# (HTTP 端口, 协议端口)
SENDER = (19601, 19600)
RECEIVERS = [(19611, 19610), (19621, 19620), (19631, 19630)]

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
    url = "http://127.0.0.1:%d%s" % (port, path)
    with urllib.request.urlopen(url, timeout=10) as response:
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
        # 业务失败（400 等）也返回 JSON 体，供断言错误文案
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


def dist_state(port):
    data = json.loads(http_get(port, "/api/dist"))
    return data.get("dist", {})


def sender_state(port):
    return dist_state(port).get("sender", {})


def node_args(store, http_port, proto_port, log_path):
    return [NODE_BIN, "--store-dir", store, "--listen-port", str(proto_port),
            "--http-port", str(http_port), "--discovery-port", "0",
            "--cloud-mqtt-host", "127.0.0.1", "--cloud-mqtt-port", str(BROKER_PORT),
            "--cloud-mqtt-topic-prefix", "fsrelay/nodes", "--cloud-mqtt-keepalive", "20",
            "--cloud-mqtt-connect-timeout", "5", "--cloud-mqtt-status-interval", "5",
            "--log-file", log_path]


def mqtt_ready(port):
    try:
        status = json.loads(http_get(port, "/api/cloud"))
        return status.get("status", {}).get("mqtt", {}).get("connected", False)
    except Exception:
        return False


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
    work = tempfile.mkdtemp(prefix="p29dist-")
    try:
        if not os.path.exists(MOSQUITTO):
            print("缺少 mosquitto，无法验证 MQTT 分发：%s" % MOSQUITTO)
            return 2

        # 1) MQTT Broker
        start_process([MOSQUITTO, "-p", str(BROKER_PORT)],
                      os.path.join(work, "mosquitto.log"))
        check("MQTT Broker 启动", wait_until(lambda: port_open(BROKER_PORT), 15))

        # 2) 3 个接收节点 + 1 个发起节点（--cloud-mqtt-host 给出即启用 MQTT）
        stores = {}
        for index, (http_port, proto_port) in enumerate(RECEIVERS):
            store = os.path.join(work, "recv-%d" % index)
            os.makedirs(store, exist_ok=True)
            stores[http_port] = store
            start_process(node_args(store, http_port, proto_port,
                                    os.path.join(work, "recv-%d.log" % index)),
                          os.path.join(work, "recv-%d.out" % index))

        sender_store = os.path.join(work, "sender")
        os.makedirs(sender_store, exist_ok=True)
        sender_log = os.path.join(work, "sender.log")
        sender_args = node_args(sender_store, SENDER[0], SENDER[1], sender_log)
        # 发起端按第 15.11 调参：256 KiB 单包、5 ms 最小间隔、512 条队列
        sender_args += ["--cloud-mqtt-max-payload", "262144",
                        "--cloud-mqtt-min-interval", "5",
                        "--cloud-mqtt-max-queue", "512"]
        start_process(sender_args, os.path.join(work, "sender.out"))

        all_ports = [SENDER[0]] + [item[0] for item in RECEIVERS]
        check("全部节点 MQTT 就绪",
              wait_until(lambda: all(mqtt_ready(item) for item in all_ports), 30))

        # 3) 源文件：300 KB 二进制 + 子目录文本（多文件清单）
        random.seed(20261212)
        blob = bytes(random.getrandbits(8) for _ in range(300 * 1024))
        with open(os.path.join(sender_store, "distfile.bin"), "wb") as handle:
            handle.write(blob)
        os.makedirs(os.path.join(sender_store, "sub"), exist_ok=True)
        note = os.path.join(sender_store, "sub", "note.txt")
        with open(note, "w", encoding="utf-8") as handle:
            handle.write("p29 分发验证文本\n")

        # 4) 发起分发
        started = http_post(SENDER[0], "/api/dist/start",
                            {"paths": ["distfile.bin", "sub/note.txt"]})
        task_id = started.get("taskId", "")
        check("分发任务启动", started.get("ok") is True, str(started)[:300])
        check("返回任务号（32 位十六进制）", len(task_id) == 32, task_id)

        # 预先订阅 summary 主题（任务收尾时发布，R4）
        summary_sub = subprocess.Popen(
            [MOSQ_SUB, "-h", "127.0.0.1", "-p", str(BROKER_PORT),
             "-t", "fsdist/v1/summary/+", "-C", "1", "-W", "60", "-v"],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)

        done = wait_until(lambda: sender_state(SENDER[0]).get("state") == "done", 45, 0.4)
        state = sender_state(SENDER[0])
        check("发起端任务收尾为 done", done, json.dumps(state)[:300])
        check("3 个接收节点全部 ready", state.get("ready") == 3, str(state.get("ready")))
        check("无 skipped", state.get("skipped") == 0, str(state.get("skipped")))
        check("收到 3 条 ack", len(state.get("acks") or []) == 3, str(state.get("acks")))
        check("分片全部发送",
              state.get("sent") == state.get("total") and state.get("total") > 0,
              "%s/%s" % (state.get("sent"), state.get("total")))

        # 4b) summary 全局汇总报文（R4）
        summary_line = ""
        try:
            summary_line, _ = summary_sub.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            summary_sub.kill()
        summary_line = (summary_line or "").strip()
        check("summary 主题收到汇总报文", bool(summary_line), "未捕获到 fsdist/v1/summary/+")
        summary = {}
        if " " in summary_line:
            try:
                summary = json.loads(summary_line.split(" ", 1)[1])
            except ValueError:
                summary = {}
        check("summary.totalNodes == 3", summary.get("totalNodes") == 3,
              str(summary.get("totalNodes")))
        check("summary.success 列出全部 3 节点", len(summary.get("success") or []) == 3,
              str(summary.get("success")))
        check("summary.failed 为空", summary.get("failed") == [], str(summary.get("failed")))
        check("summary.bytes > 0", (summary.get("bytes") or 0) > 0, str(summary.get("bytes")))
        check("summary.elapsedMs >= 0", (summary.get("elapsedMs") or -1) >= 0,
              str(summary.get("elapsedMs")))

        # 5) 接收端内容校验
        for http_port, _ in RECEIVERS:
            recv_file = os.path.join(stores[http_port], "distfile.bin")
            recv_note = os.path.join(stores[http_port], "sub", "note.txt")
            check("节点 %d 收到 distfile.bin" % http_port, os.path.exists(recv_file))
            if os.path.exists(recv_file):
                check("节点 %d 二进制内容一致" % http_port,
                      sha256_of(recv_file) == sha256_of(
                          os.path.join(sender_store, "distfile.bin")))
            check("节点 %d 收到子目录文件" % http_port, os.path.exists(recv_note))
            if os.path.exists(recv_note):
                check("节点 %d 文本内容一致" % http_port,
                      open(recv_note, "rb").read() == open(note, "rb").read())
            receiver = dist_state(http_port).get("receiver", {})
            check("节点 %d 接收器已复位" % http_port, receiver.get("active") is False,
                  str(receiver)[:200])

        # 6) 状态接口不含地址与端口明文
        for http_port in all_ports:
            text = http_get(http_port, "/api/dist")
            check("节点 %d /api/dist 无地址泄漏" % http_port,
                  "127.0.0.1" not in text and str(BROKER_PORT) not in text)

        # 7) 取消任务：8 MB / 64 片，发送途中取消
        big = bytes(random.getrandbits(8) for _ in range(8 * 1024 * 1024))
        with open(os.path.join(sender_store, "bigfile.bin"), "wb") as handle:
            handle.write(big)
        big_start = http_post(SENDER[0], "/api/dist/start", {"paths": ["bigfile.bin"]})
        check("大文件任务启动", big_start.get("ok") is True, str(big_start)[:200])
        time.sleep(0.8)
        canceled = http_post(SENDER[0], "/api/dist/cancel", {})
        check("取消请求成功", canceled.get("ok") is True, str(canceled)[:200])
        check("任务状态为 canceled",
              wait_until(lambda: sender_state(SENDER[0]).get("state") == "canceled", 10, 0.3),
              sender_state(SENDER[0]).get("state"))
        for http_port, _ in RECEIVERS:
            check("节点 %d 无残留半文件" % http_port,
                  wait_until(lambda p=http_port: not os.path.exists(
                      os.path.join(stores[p], "bigfile.bin"))
                  and not os.path.exists(os.path.join(stores[p], "bigfile.bin.part")),
                  8, 0.3))

        # 8) 越界路径在发起端被拒绝
        denied = http_post(SENDER[0], "/api/dist/start", {"paths": ["../evil.txt"]})
        check("越界路径被拒绝", denied.get("ok") is False, str(denied)[:200])
        check("错误提示含越界说明", "越界" in str(denied.get("error", "")),
              str(denied.get("error", "")))

        # 9) 收尾
        http_post(SENDER[0], "/api/dist/cancel", {})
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
