#!/usr/bin/env python3
"""P25：单节点经云端中转的文件推送/拉取 集成测试。

拓扑：一个 FileServerCloud（明文，测试端口 9720/9721/9722）+ 两个 FileServer 节点
（A=推送方，B=接收方）。节点通过 --cloud-url 接入云端，推送时用 --to-sn 指定目标。

覆盖：
  1. 令牌错误 → 握手被拒（unauthorized），任务失败
  2. 实时中转推送（含 1 MiB 随机数据 SHA-256 一致性）
  3. 并发 4 条通道同时推送
  4. 实时中转拉取（A 从 B 拉）
  5. 目标离线 → 自动落云端暂存；目标上线后自动取回
  6. 目标离线时拉取 → 失败（target_offline）
  7. 云端重启后节点自动重连，随后推送仍成功

仅依赖 Python 标准库与已编译的 FileServer / FileServerCloud。
"""

import hashlib
import http.client
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CLOUD_BIN = os.path.join(ROOT, "bin", "FileServerCloud.exe")
NODE_BIN = os.path.join(ROOT, "bin", "FileServer.exe")
if not os.path.exists(CLOUD_BIN):
    CLOUD_BIN = os.path.join(ROOT, "bin", "FileServerCloud")
if not os.path.exists(NODE_BIN):
    NODE_BIN = os.path.join(ROOT, "bin", "FileServer")

TUNNEL_PORT = 9720
SPOOL_PORT = 9721
ADMIN_PORT = 9722
PORT_A = 9602
PORT_B = 9603

SN_A = "FS-20261212-C1D2E3"
SN_B = "FS-20261212-F4A5B6"

PASS = 0
FAIL = 0
WORK = tempfile.mkdtemp(prefix="p25-")


def check(name, condition, detail=""):
    global PASS, FAIL
    if condition:
        PASS += 1
        print("  [PASS] %s" % name)
    else:
        FAIL += 1
        print("  [FAIL] %s %s" % (name, detail))


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def write_file(path, data):
    parent = os.path.dirname(path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(data)


def read_log(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


def wait_log(path, needle, timeout=30.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if needle in read_log(path):
            return True
        time.sleep(0.2)
    return False


def wait_file(path, expected_sha, timeout=60.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            try:
                if sha256_of(path) == expected_sha:
                    return True
            except OSError:
                pass
        time.sleep(0.2)
    return False


def wait_port(port, timeout=20.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1):
                return True
        except OSError:
            time.sleep(0.2)
    return False


def stop_process(proc):
    if proc is None or proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


class Cloud:
    def __init__(self):
        self.dir = os.path.join(WORK, "cloud")
        os.makedirs(self.dir, exist_ok=True)
        self.log_path = os.path.join(self.dir, "cloud.log")
        self.proc = None
        self.tokens = {}

    def cli(self, *args):
        return subprocess.run([CLOUD_BIN, "--data-dir", self.dir] + list(args),
                              capture_output=True, text=True, timeout=60)

    def register(self, sn):
        result = self.cli("--add-node", sn, "--name", "P25-" + sn[-4:])
        if result.returncode != 0:
            raise RuntimeError("登记节点失败：%s" % result.stderr)
        text = result.stdout
        marker = "："
        token = text[text.rindex(marker) + len(marker):].strip()
        self.tokens[sn] = token
        return token

    def start(self):
        log = open(self.log_path, "ab")
        self.proc = subprocess.Popen(
            [CLOUD_BIN, "--data-dir", self.dir, "--allow-plaintext", "--allow-all",
             "--tunnel-port", str(TUNNEL_PORT), "--spool-port", str(SPOOL_PORT),
             "--admin-port", str(ADMIN_PORT), "--spool-ttl-hours", "2",
             "--heartbeat", "2000", "--dead-timeout", "12000"],
            stdout=log, stderr=subprocess.STDOUT)
        log.close()
        deadline = time.time() + 20
        while time.time() < deadline:
            try:
                conn = http.client.HTTPConnection("127.0.0.1", SPOOL_PORT, timeout=1)
                conn.request("GET", "/healthz")
                if conn.getresponse().status == 200:
                    conn.close()
                    return
            except OSError:
                time.sleep(0.2)
        raise RuntimeError("云端未在 20s 内就绪")

    def stop(self):
        stop_process(self.proc)
        self.proc = None


class Node:
    def __init__(self, name, sn, cloud, listen_port=0):
        self.name = name
        self.sn = sn
        self.cloud = cloud
        self.listen_port = listen_port
        self.store = os.path.join(WORK, name)
        os.makedirs(self.store, exist_ok=True)
        self.log_path = os.path.join(WORK, name + ".log")
        self.proc = None
        # 预置节点身份：真实部署里 SN 由节点生成后登记到云端，这里直接给定便于断言。
        config_dir = os.path.join(self.store, ".fileserver")
        os.makedirs(config_dir, exist_ok=True)
        write_file(os.path.join(config_dir, "node.json"),
                   json.dumps({"sn": sn, "name": name}).encode("utf-8"))

    def args(self, extra=(), listen_port=None):
        port = self.listen_port if listen_port is None else listen_port
        return [NODE_BIN,
                "--store-dir", self.store,
                "--listen-port", str(port),
                "--http-port", "0",
                "--discovery-port", "0",
                "--cloud-url", "fs://127.0.0.1:%d" % TUNNEL_PORT,
                "--cloud-token", self.cloud.tokens[self.sn],
                "--cloud-connect-timeout", "8",
                "--cloud-spool-drain", "3",
                "--retries", "0"] + list(extra)

    def start(self, extra=(), wait_ready=True, timeout=30.0):
        log = open(self.log_path, "ab")
        self.proc = subprocess.Popen(self.args(extra), stdout=log, stderr=subprocess.STDOUT)
        log.close()
        if wait_ready:
            if not wait_log(self.log_path, "CLOUD_READY", timeout):
                raise RuntimeError("节点 %s 未就绪，日志：%s" % (self.name, self.log_path))
        return self.proc

    def run(self, extra, timeout=90.0):
        """一次性节点进程：跑完任务后自动退出（listen-port 0）"""
        log = open(self.log_path, "ab")
        proc = subprocess.Popen(self.args(extra, listen_port=0),
                                stdout=log, stderr=subprocess.STDOUT)
        log.close()
        try:
            return proc.wait(timeout=timeout), read_log(self.log_path)
        except subprocess.TimeoutExpired:
            stop_process(proc)
            return -1, read_log(self.log_path)

    def path(self, *parts):
        return os.path.join(self.store, *parts)

    def stop(self):
        stop_process(self.proc)
        self.proc = None


def main():
    print("P25 云端中转集成测试（工作目录 %s）" % WORK)
    cloud = Cloud()
    node_a = Node("A", SN_A, cloud, PORT_A)
    node_b = Node("B", SN_B, cloud, PORT_B)
    try:
        cloud.register(SN_A)
        cloud.register(SN_B)
        cloud.start()

        print("[1] 令牌错误被拒绝")
        wrong = Node("wrong", SN_A, cloud)
        wrong.store = os.path.join(WORK, "wrong")
        os.makedirs(wrong.store, exist_ok=True)
        bad_args = [NODE_BIN, "--store-dir", wrong.store, "--listen-port", "0",
                    "--http-port", "0", "--discovery-port", "0",
                    "--cloud-url", "fs://127.0.0.1:%d" % TUNNEL_PORT,
                    "--cloud-token", "fst_bad_token", "--cloud-connect-timeout", "5",
                    "--to-sn", SN_B,
                    "--send", os.path.join(WORK, "wrong.txt") + "=wrong.txt"]
        write_file(os.path.join(WORK, "wrong.txt"), b"x" * 1024)
        log = open(os.path.join(WORK, "wrong.log"), "ab")
        proc = subprocess.Popen(bad_args, stdout=log, stderr=subprocess.STDOUT)
        log.close()
        try:
            code = proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            stop_process(proc)
            code = -1
        text = read_log(os.path.join(WORK, "wrong.log"))
        check("错误令牌无法接入", code != 0, "exit=%s" % code)
        check("日志出现 unauthorized", "unauthorized" in text, text[-300:])

        print("[2] 实时中转推送")
        node_b.start()
        payload = os.urandom(1024 * 1024 + 12345)
        src = os.path.join(WORK, "src", "big.bin")
        write_file(src, payload)
        digest = hashlib.sha256(payload).hexdigest()
        code, text = node_a.run(["--to-sn", SN_B, "--send", src + "=incoming/big.bin"])
        check("推送任务退出码 0", code == 0, "exit=%s %s" % (code, text[-400:]))
        check("接收端文件 SHA-256 一致",
              wait_file(node_b.path("incoming", "big.bin"), digest),
              node_b.path("incoming", "big.bin"))

        print("[3] 并发 4 条通道推送")
        specs = []
        digests = {}
        for index in range(4):
            data = os.urandom(256 * 1024 + index * 7919)
            path = os.path.join(WORK, "src", "multi%d.bin" % index)
            write_file(path, data)
            digests["multi%d.bin" % index] = hashlib.sha256(data).hexdigest()
            specs += ["--send", path + "=multi/multi%d.bin" % index]
        code, text = node_a.run(["--to-sn", SN_B, "--max-outbound", "4"] + specs, timeout=120)
        ok_concurrent = code == 0
        for name, digest in digests.items():
            ok_concurrent = ok_concurrent and wait_file(node_b.path("multi", name), digest, 60)
        check("4 个并发推送全部到达", ok_concurrent, text[-400:])

        print("[4] 实时中转拉取")
        pull_data = os.urandom(512 * 1024)
        digest = hashlib.sha256(pull_data).hexdigest()
        write_file(node_b.path("share", "pull.bin"), pull_data)
        code, text = node_a.run(["--to-sn", SN_B, "--pull",
                                "share/pull.bin=" + os.path.join(WORK, "pulled.bin")])
        check("拉取任务退出码 0", code == 0, "exit=%s %s" % (code, text[-400:]))
        check("拉取内容 SHA-256 一致",
              os.path.exists(os.path.join(WORK, "pulled.bin"))
              and sha256_of(os.path.join(WORK, "pulled.bin")) == digest)

        print("[5] 目标离线 → 云端暂存 → 上线取回")
        node_b.stop()
        time.sleep(1.5)
        offline_data = os.urandom(384 * 1024)
        offline_src = os.path.join(WORK, "src", "offline.bin")
        write_file(offline_src, offline_data)
        offline_digest = hashlib.sha256(offline_data).hexdigest()
        code, text = node_a.run(["--to-sn", SN_B, "--send", offline_src + "=spooled/offline.bin"])
        check("离线推送落地到暂存", code == 0 and "SPOOL" in text, text[-500:])
        node_b.start()
        check("目标上线后自动取回",
              wait_file(node_b.path("spooled", "offline.bin"), offline_digest, 90),
              node_b.path("spooled", "offline.bin"))

        print("[6] 目标离线时拉取失败")
        node_b.stop()
        time.sleep(1.5)
        code, text = node_a.run(["--to-sn", SN_B, "--pull",
                                 "share/pull.bin=" + os.path.join(WORK, "pulled2.bin")])
        check("离线拉取以非 0 退出", code != 0, "exit=%s" % code)
        check("错误码为 target_offline", "target_offline" in text, text[-300:])

        print("[7] 云端重启后节点自动重连")
        node_b.start()
        cloud.stop()
        time.sleep(2.0)
        cloud.start()
        reconnected = wait_log(node_b.log_path, "CLOUD_READY", 45.0) and \
            read_log(node_b.log_path).count("CLOUD_READY") >= 2
        check("节点重连并重新上线", reconnected, node_b.log_path)
        after_data = os.urandom(128 * 1024)
        after_src = os.path.join(WORK, "src", "after.bin")
        write_file(after_src, after_data)
        after_digest = hashlib.sha256(after_data).hexdigest()
        code, text = node_a.run(["--to-sn", SN_B, "--send", after_src + "=after/after.bin"])
        check("重连后推送成功",
              code == 0 and wait_file(node_b.path("after", "after.bin"), after_digest, 60),
              text[-400:])
    finally:
        node_a.stop()
        node_b.stop()
        cloud.stop()

    print("\nP25 结果：通过 %d，失败 %d（工作目录 %s）" % (PASS, FAIL, WORK))
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
