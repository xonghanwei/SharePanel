#!/usr/bin/env python3
"""P29 断线恢复端到端：接收端位图重报与 announce 重播（第 15.5 / 15.15-1）。

场景：
  A. broker 重启：分发进行中杀掉 mosquitto 再拉起，所有节点自动重连；
     接收端重报 receiving + 缺片位图（reReports>=1），发起端定点补发
     （recoveryResends 或 nackResends>=1），最终全部节点内容一致；
  B. 迟到节点：接收节点晚于首播 announce 启动，发起端 join 窗口 ready==0
     按 15.5 重播 announce（最多 3 次）；迟到节点就绪后注入 control{replay}
     请求，发起端响应重播（announceReplays 计数增加），任务最终 done。

依赖：Python 标准库、bin/FileServer.exe、mosquitto.exe / mosquitto_pub.exe。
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
MOSQ_PUB = r"C:\Program Files\mosquitto\mosquitto_pub.exe"

BROKER_PORT = 11985
SENDER = (19671, 19670)
RECEIVERS = [(19681, 19680), (19691, 19690)]
LATE_RECEIVERS = [(19701, 19700), (19711, 19710)]  # 场景 B 独立端口，避开旧进程
RESUME_SENDER = (19721, 19720)                     # 场景 C：断点续跑
RESUME_RECEIVERS = [(19731, 19730), (19741, 19740)]

PASS = 0
FAIL = 0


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


class Runner:
    """按角色管理子进程，避免误杀。"""

    def __init__(self):
        self.brokers = []
        self.receivers = []
        self.senders = []
        self.procs = []

    def start(self, args, log_path, role):
        log = open(log_path, "wb")
        proc = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT)
        log.close()
        self.procs.append(proc)
        {"broker": self.brokers, "receiver": self.receivers,
         "sender": self.senders}[role].append(proc)
        return proc

    def kill_group(self, group):
        for proc in group:
            try:
                proc.kill()
            except OSError:
                pass
        del group[:]  # 清空组，保证后续 start 的进程可按索引定位

    def kill_all(self):
        self.kill_group(self.procs)


def dist_state(port):
    return json.loads(http_get(port, "/api/dist")).get("dist", {})


def sender_state(port):
    return dist_state(port).get("sender", {})


def receiver_state(port):
    return dist_state(port).get("receiver", {})


def node_args(store, http_port, proto_port, log_path):
    return [NODE_BIN, "--store-dir", store, "--listen-port", str(proto_port),
            "--http-port", str(http_port), "--discovery-port", "0",
            "--cloud-mqtt-host", "127.0.0.1", "--cloud-mqtt-port", str(BROKER_PORT),
            "--cloud-mqtt-topic-prefix", "fsrelay/nodes", "--cloud-mqtt-keepalive", "20",
            "--cloud-mqtt-connect-timeout", "5", "--cloud-mqtt-status-interval", "5",
            "--cloud-mqtt-max-payload", "262144",
            "--cloud-mqtt-min-interval", "5",
            "--cloud-mqtt-max-queue", "512",
            "--log-file", log_path]


def mqtt_ready(port):
    try:
        status = json.loads(http_get(port, "/api/cloud"))
        return status.get("status", {}).get("mqtt", {}).get("connected", False)
    except Exception:
        return False


def start_broker(runner, work, name="mosquitto.log"):
    proc = runner.start([MOSQUITTO, "-p", str(BROKER_PORT)], os.path.join(work, name), "broker")
    check("broker 监听 %d" % BROKER_PORT,
          wait_until(lambda: port_open(BROKER_PORT), 15))
    return proc


def start_nodes(runner, work, specs, prefix, role="receiver"):
    """specs: [(http_port, proto_port)]；返回 {http_port: store}"""
    stores = {}
    for index, (http_port, proto_port) in enumerate(specs):
        store = os.path.join(work, "%s-%d" % (prefix, index))
        os.makedirs(store, exist_ok=True)
        stores[http_port] = store
        runner.start(node_args(store, http_port, proto_port,
                               os.path.join(work, "%s-%d.log" % (prefix, index))),
                     os.path.join(work, "%s-%d.out" % (prefix, index)), role)
    return stores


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
    work = tempfile.mkdtemp(prefix="p29recover-")
    runner = Runner()
    try:
        if not os.path.exists(MOSQUITTO):
            print("缺少 mosquitto：%s" % MOSQUITTO)
            return 2
        random.seed(2912)
        sender_store = os.path.join(work, "sender")
        os.makedirs(sender_store, exist_ok=True)

        # ---------- 场景 A：broker 重启后的位图重报与补发 ----------
        print("[A] broker 重启恢复")
        start_broker(runner, work)
        recv_stores = start_nodes(runner, work, RECEIVERS, "recv")

        runner.start(node_args(sender_store, SENDER[0], SENDER[1],
                               os.path.join(work, "sender.log")),
                     os.path.join(work, "sender.out"), "sender")
        all_ports = [SENDER[0]] + [item[0] for item in RECEIVERS]
        check("全部节点 MQTT 就绪",
              wait_until(lambda: all(mqtt_ready(item) for item in all_ports), 30))

        blob = bytes(random.getrandbits(8) for _ in range(16 * 1024 * 1024))  # 128 片，确保 broker 死亡时必有缺片
        src_path = os.path.join(sender_store, "recover.bin")
        with open(src_path, "wb") as handle:
            handle.write(blob)

        started = http_post(SENDER[0], "/api/dist/start", {"paths": ["recover.bin"]})
        check("分发任务启动", started.get("ok") is True, str(started)[:200])

        # 0.6 秒后杀 broker：此时部分分片已发出（断链期间发起端队列被清空，
        # 接收端位图保留），重启后由接收端位图重报触发补发
        time.sleep(0.6)
        runner.kill_group(runner.brokers)
        time.sleep(1.0)
        start_broker(runner, work, "mosquitto-restart.log")
        check("全部节点重连完成",
              wait_until(lambda: all(mqtt_ready(item) for item in all_ports), 40))

        done = wait_until(lambda: sender_state(SENDER[0]).get("state") == "done", 60, 0.4)
        state = sender_state(SENDER[0])
        check("断链后任务最终 done", done, json.dumps(state)[:300])
        check("接收端发生位图重报（reReports>=1）",
              any(receiver_state(port).get("reReports", 0) >= 1 for port, _ in RECEIVERS),
              str([(port, receiver_state(port).get("reReports")) for port, _ in RECEIVERS]))
        total_resends = (state.get("recoveryResends", 0) + state.get("nackResends", 0))
        check("发起端发生定点补发（>=1 片）", total_resends >= 1,
              "recovery=%s nack=%s" % (state.get("recoveryResends"), state.get("nackResends")))
        for http_port, _ in RECEIVERS:
            recv_file = os.path.join(recv_stores[http_port], "recover.bin")
            check("节点 %d 文件存在" % http_port, os.path.exists(recv_file))
            if os.path.exists(recv_file):
                check("节点 %d 内容一致（断链后补齐）" % http_port,
                      sha256_of(recv_file) == sha256_of(src_path))

        # ---------- 场景 B：迟到节点（announce 重播）+ replay 请求 ----------
        print("[B] 迟到节点经 announce 重播与 replay 请求加入")
        replays_before = state.get("announceReplays", 0)
        # 停掉场景 A 的接收端进程：本场景只考察迟到节点（端口互不冲突）
        runner.kill_group(runner.receivers)
        late_blob = bytes(random.getrandbits(8) for _ in range(200 * 1024))
        with open(os.path.join(sender_store, "late.bin"), "wb") as handle:
            handle.write(late_blob)

        # 此刻仅发起端在线：join 窗口 ready==0 将触发 announce 重播（最多 3 次）
        late_task = http_post(SENDER[0], "/api/dist/start", {"paths": ["late.bin"]})
        check("迟到场景任务启动", late_task.get("ok") is True, str(late_task)[:200])
        task_id = late_task.get("taskId", "")

        # 1.5 秒后启动迟到节点：错过 t=0 首播，t=3 重播时可能仍未连上，
        # t=6 第三次重播时必然在线；4.5 秒处注入 replay 请求验证协议通路
        time.sleep(1.5)
        late_stores = start_nodes(runner, work, LATE_RECEIVERS, "late")
        late_ports = [item[0] for item in LATE_RECEIVERS]
        check("迟到节点 MQTT 就绪",
              wait_until(lambda: all(mqtt_ready(item) for item in late_ports), 30))

        if task_id and os.path.exists(MOSQ_PUB):
            subprocess.run([MOSQ_PUB, "-h", "127.0.0.1", "-p", str(BROKER_PORT),
                            "-t", "fsdist/v1/control/%s" % task_id,
                            "-m", json.dumps({"action": "replay", "sn": "FS-REPLAY-TEST"})],
                           capture_output=True, timeout=10)

        late_done = wait_until(
            lambda: sender_state(SENDER[0]).get("taskId") == task_id
            and sender_state(SENDER[0]).get("state") == "done", 60, 0.4)
        late_state = sender_state(SENDER[0])
        check("迟到节点加入后任务 done", late_done, json.dumps(late_state)[:300])
        check("迟到节点全部 ready", late_state.get("ready") == 2, str(late_state.get("ready")))
        check("发起端发生清单重播（announceReplays 增加）",
              late_state.get("announceReplays", 0) > replays_before,
              "before=%s after=%s" % (replays_before, late_state.get("announceReplays")))
        for http_port, _ in LATE_RECEIVERS:
            late_file = os.path.join(late_stores[http_port], "late.bin")
            check("迟到节点 %d 收到 late.bin" % http_port, os.path.exists(late_file))
            if os.path.exists(late_file):
                check("迟到节点 %d 内容一致" % http_port,
                      sha256_of(late_file) == sha256_of(
                          os.path.join(sender_store, "late.bin")))

        # 收尾：状态接口无地址泄漏
        for http_port in [SENDER[0]] + late_ports:
            text = http_get(http_port, "/api/dist")
            check("节点 %d /api/dist 无地址泄漏" % http_port,
                  "127.0.0.1" not in text and str(BROKER_PORT) not in text)

        # ---------- 场景 C：发起端进程重启（task.json 断点续跑）+ 静默 NACK ----------
        print("[C] 发起端断点续跑与接收端静默 NACK")
        # 停掉场景 A/B 的所有接收端与发起端进程，避免存活节点参与场景 C 的广播接收
        runner.kill_group(runner.receivers)
        runner.kill_group(runner.senders)
        time.sleep(0.5)

        resume_stores = start_nodes(runner, work, RESUME_RECEIVERS, "resume")
        runner.start(node_args(os.path.join(work, "sender-c"), RESUME_SENDER[0],
                               RESUME_SENDER[1], os.path.join(work, "sender-c.log")),
                     os.path.join(work, "sender-c.out"), "sender")
        resume_ports = [RESUME_SENDER[0]] + [item[0] for item in RESUME_RECEIVERS]
        check("场景 C 节点 MQTT 就绪",
              wait_until(lambda: all(mqtt_ready(item) for item in resume_ports), 30))

        big_blob = os.urandom(32 * 1024 * 1024)  # 256 片 @128 KiB
        resume_src = os.path.join(work, "sender-c", "resume.bin")
        with open(resume_src, "wb") as handle:
            handle.write(big_blob)

        resume_task = http_post(RESUME_SENDER[0], "/api/dist/start", {"paths": ["resume.bin"]})
        check("续跑场景任务启动", resume_task.get("ok") is True, str(resume_task)[:200])
        resume_task_id = resume_task.get("taskId", "")

        # 4 秒后杀掉发起端进程：join 窗口（3 s）已结束、检查点状态为 Streaming，
        # 约 130 片已发出、接收端位图有洞
        time.sleep(4.0)
        runner.kill_group(runner.senders)
        # 等待 6 秒：静默 NACK 定时器到期（位图有洞 + 5 s 无新分片）
        time.sleep(6.0)

        # 同一 store 重启发起端：检查点恢复任务，finish 栅栏索要缺片
        runner.start(node_args(os.path.join(work, "sender-c"), RESUME_SENDER[0],
                               RESUME_SENDER[1], os.path.join(work, "sender-c2.log")),
                     os.path.join(work, "sender-c2.out"), "sender")
        check("重启发起端 MQTT 就绪", wait_until(lambda: mqtt_ready(RESUME_SENDER[0]), 30))

        resume_done = wait_until(
            lambda: sender_state(RESUME_SENDER[0]).get("taskId") == resume_task_id
            and sender_state(RESUME_SENDER[0]).get("state") == "done", 90, 0.5)
        resume_state = sender_state(RESUME_SENDER[0])
        check("断点续跑后任务 done", resume_done, json.dumps(resume_state)[:300])
        check("发起端发生过检查点恢复（resumedTotal>=1）",
              resume_state.get("resumedTotal", 0) >= 1,
              str(resume_state.get("resumedTotal")))
        check("接收端发生静默 NACK（silentNacks>=1）",
              any(receiver_state(port).get("silentNacks", 0) >= 1
                  for port, _ in RESUME_RECEIVERS),
              str([(port, receiver_state(port).get("silentNacks"))
                   for port, _ in RESUME_RECEIVERS]))
        for http_port, _ in RESUME_RECEIVERS:
            resume_file = os.path.join(resume_stores[http_port], "resume.bin")
            check("续跑节点 %d 收到 resume.bin" % http_port, os.path.exists(resume_file))
            if os.path.exists(resume_file):
                check("续跑节点 %d 内容一致" % http_port,
                      sha256_of(resume_file) == sha256_of(resume_src))

        # ---------- 场景 D：接收端进程重启（磁盘检查点恢复，R1） ----------
        print("[D] 接收端进程重启后的位图恢复续收")
        # 清场：场景 C 的 resume 节点与发起端进程仍在运行，必须先停掉
        runner.kill_group(runner.receivers)
        runner.kill_group(runner.senders)
        time.sleep(0.5)
        # broker 仍存活；复用场景 A 的端口与新建 store（node.json 由节点自动生成）
        recv_d_stores = start_nodes(runner, work, RECEIVERS, "recv-d")
        runner.start(node_args(os.path.join(work, "sender-d"), SENDER[0], SENDER[1],
                               os.path.join(work, "sender-d.log")),
                     os.path.join(work, "sender-d.out"), "sender")
        d_ports = [SENDER[0]] + [item[0] for item in RECEIVERS]
        check("场景 D 节点 MQTT 就绪",
              wait_until(lambda: all(mqtt_ready(item) for item in d_ports), 30))

        d_blob = os.urandom(8 * 1024 * 1024)  # 64 片
        d_src = os.path.join(work, "sender-d", "resumerecv.bin")
        with open(d_src, "wb") as handle:
            handle.write(d_blob)

        # 预订发起端终态观测
        d_start = http_post(SENDER[0], "/api/dist/start", {"paths": ["resumerecv.bin"]})
        check("场景 D 任务启动", d_start.get("ok") is True, str(d_start)[:200])
        d_task_id = d_start.get("taskId", "")

        # 2.0 秒后（发送中段，检查点已落盘且位图部分填充）杀掉第一个接收节点进程
        time.sleep(2.0)
        runner.receivers[0].kill()
        time.sleep(1.0)
        # 同 store 重启：MQTT 连上后扫描 .fileserver/dist-recv → replay → 恢复续收
        runner.start(node_args(recv_d_stores[RECEIVERS[0][0]], RECEIVERS[0][0], RECEIVERS[0][1],
                               os.path.join(work, "recv-d0-restart.log")),
                     os.path.join(work, "recv-d0-restart.out"), "receiver")

        d_done = wait_until(
            lambda: sender_state(SENDER[0]).get("taskId") == d_task_id
            and sender_state(SENDER[0]).get("state") == "done", 120, 0.5)
        check("接收端重启后任务仍 done", d_done,
              json.dumps(sender_state(SENDER[0]))[:300])
        check("重启节点发生过检查点恢复（resumedTotal>=1）",
              receiver_state(RECEIVERS[0][0]).get("resumedTotal", 0) >= 1,
              str(receiver_state(RECEIVERS[0][0]).get("resumedTotal")))
        d_file = os.path.join(recv_d_stores[RECEIVERS[0][0]], "resumerecv.bin")
        check("重启节点最终收到 resumerecv.bin", os.path.exists(d_file))
        if os.path.exists(d_file):
            check("重启节点内容一致", sha256_of(d_file) == sha256_of(d_src))
        d_file1 = os.path.join(recv_d_stores[RECEIVERS[1][0]], "resumerecv.bin")
        check("未重启节点收到 resumerecv.bin", os.path.exists(d_file1))
        if os.path.exists(d_file1):
            check("未重启节点内容一致", sha256_of(d_file1) == sha256_of(d_src))

        return 0 if FAIL == 0 else 1
    finally:
        runner.kill_all()


if __name__ == "__main__":
    code = main()
    print("\n通过 %d 项，失败 %d 项" % (PASS, FAIL))
    sys.exit(code)
