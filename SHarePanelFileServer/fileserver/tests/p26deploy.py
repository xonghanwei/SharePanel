#!/usr/bin/env python3
"""P26：云端正式部署（WSL2 + Ubuntu + systemd）全流程验收测试。

被测环境：
  - 云端：WSL2 内 Ubuntu 24.04，systemd 用户级单元 fileserver-cloud，TLS 常驻 9700/9701
  - 节点：Windows 侧 FileServer.exe（两个 SN），经 127.0.0.1 转发接入 WSL 内的云端

覆盖（对应开发文档 12.5 用例矩阵中可在本环境复现的项）：
  1. 正式 TLS 链路 /healthz
  2. 实时推送（1 MiB，SHA-256 一致）
  3. 并发 4 条通道
  4. 实时拉取
  5. 目标离线 → 暂存 → 上线取回
  6. systemd 重启服务 → 节点自动重连并继续推送
  7. 错误令牌被拒
  8. ACL 拒绝（未授权方向 open 失败）
  9. 同 SN 双开 epoch 抢占
 10. 小文件批量（60 × 8 KiB）稳定性

依赖：WSL 内已部署云端（deploy/install-cloud.sh --user-mode），Windows 侧已编译 FileServer.exe。
"""

import hashlib
import http.client
import json
import os
import shutil
import ssl
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
NODE_BIN = os.path.join(ROOT, "bin", "FileServer.exe")
if not os.path.exists(NODE_BIN):
    NODE_BIN = os.path.join(ROOT, "bin", "FileServer")

TUNNEL_PORT = 9700
SPOOL_PORT = 9701
PORT_A = 9606
PORT_B = 9607

SN_A = "FS-20261212-D1E2F3"
SN_B = "FS-20261212-A4B5C6"

WORK = tempfile.mkdtemp(prefix="p26-")
CA_PATH = os.path.join(WORK, "cloud-ca.crt")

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


def wsl(command, timeout=120):
    """在 WSL 默认发行版里执行 bash 命令，返回 (code, stdout)"""
    result = subprocess.run(["wsl.exe", "-e", "bash", "-lc", command],
                            capture_output=True, timeout=timeout)
    return result.returncode, result.stdout.decode("utf-8", "replace")


def wsl_cloud(*args, timeout=120):
    quoted = " ".join("'%s'" % item.replace("'", "'\\''") for item in args)
    return wsl("$HOME/fsbuild/bin/FileServerCloud " + quoted, timeout=timeout)


def read_log(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


def wait_log(path, needle, timeout=45.0, count=1):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if read_log(path).count(needle) >= count:
            return True
        time.sleep(0.3)
    return False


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


def wait_file(path, digest, timeout=90.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            try:
                if sha256_of(path) == digest:
                    return True
            except OSError:
                pass
        time.sleep(0.25)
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


def health():
    context = ssl.create_default_context(cafile=CA_PATH)
    conn = http.client.HTTPSConnection("127.0.0.1", SPOOL_PORT, context=context, timeout=10)
    conn.request("GET", "/healthz")
    response = conn.getresponse()
    body = response.read().decode()
    conn.close()
    return response.status, body


def metrics():
    context = ssl.create_default_context(cafile=CA_PATH)
    conn = http.client.HTTPSConnection("127.0.0.1", SPOOL_PORT, context=context, timeout=10)
    conn.request("GET", "/metrics")
    response = conn.getresponse()
    body = response.read().decode()
    conn.close()
    return body


def cloud_data_dir():
    return "/home/%s/fscloud/data" % wsl_user()


def register_node(sn, name):
    data_dir = cloud_data_dir()
    code, output = wsl_cloud("--data-dir", data_dir, "--add-node", sn, "--name", name)
    if "fst_" not in output:
        code, output = wsl_cloud("--data-dir", data_dir, "--rotate-node", sn)
    if "fst_" not in output:
        raise RuntimeError("登记/轮换令牌失败：%s" % output)
    return output[output.index("fst_"):].strip()


def wsl_user():
    code, output = wsl("whoami")
    return output.strip()


class Node:
    def __init__(self, name, sn, token, listen_port=0):
        self.name = name
        self.sn = sn
        self.token = token
        self.listen_port = listen_port
        self.store = os.path.join(WORK, name)
        os.makedirs(os.path.join(self.store, ".fileserver"), exist_ok=True)
        write_file(os.path.join(self.store, ".fileserver", "node.json"),
                   json.dumps({"sn": sn, "name": name}).encode("utf-8"))
        self.log_path = os.path.join(WORK, name + ".log")
        self.proc = None

    def args(self, extra=(), listen_port=None):
        port = self.listen_port if listen_port is None else listen_port
        return [NODE_BIN, "--store-dir", self.store,
                "--listen-port", str(port), "--http-port", "0", "--discovery-port", "0",
                "--cloud-url", "fstls://127.0.0.1:%d" % TUNNEL_PORT,
                "--cloud-token", self.token, "--cloud-ca", CA_PATH,
                "--cloud-connect-timeout", "8", "--cloud-spool-drain", "3",
                "--retries", "0"] + list(extra)

    def start(self, timeout=45.0):
        log = open(self.log_path, "ab")
        self.proc = subprocess.Popen(self.args(), stdout=log, stderr=subprocess.STDOUT)
        log.close()
        if not wait_log(self.log_path, "CLOUD_READY", timeout):
            raise RuntimeError("节点 %s 未就绪：%s" % (self.name, read_log(self.log_path)[-500:]))
        return self.proc

    def run(self, extra, timeout=120.0):
        log = open(self.log_path, "ab")
        proc = subprocess.Popen(self.args(extra, listen_port=0), stdout=log,
                                stderr=subprocess.STDOUT)
        log.close()
        try:
            code = proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            stop_process(proc)
            code = -1
        return code, read_log(self.log_path)

    def path(self, *parts):
        return os.path.join(self.store, *parts)

    def stop(self):
        stop_process(self.proc)
        self.proc = None


def prepare_environment():
    global CA_PATH
    code, output = wsl("base64 -w0 < $HOME/fscloud/ca.crt")
    if code != 0 or not output.strip():
        raise RuntimeError("无法读取云端 CA：%s" % output)
    import base64
    write_file(CA_PATH, base64.b64decode(output.strip()))
    data_dir = cloud_data_dir()
    # 登记与 ACL 必须在服务停止时做，避免元数据并发覆盖。
    wsl("systemctl --user stop fileserver-cloud || true")
    token_a = register_node(SN_A, "win-A")
    token_b = register_node(SN_B, "win-B")
    wsl_cloud("--data-dir", data_dir, "--set-acl", "%s:%s:push,pull" % (SN_A, SN_B))
    wsl("systemctl --user start fileserver-cloud")
    time.sleep(1.5)
    return token_a, token_b


def main():
    print("P26 正式部署验收（工作目录 %s）" % WORK)
    if not os.path.exists(NODE_BIN):
        print("缺少 %s" % NODE_BIN)
        return 1
    token_a, token_b = prepare_environment()
    # WSL2 在最后一个 wsl.exe 客户端退出后会回收实例，测试期间用一个休眠会话保活。
    keepalive = subprocess.Popen(["wsl.exe", "-e", "sleep", "infinity"],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    node_a = Node("A", SN_A, token_a, PORT_A)
    node_b = Node("B", SN_B, token_b, PORT_B)
    try:
        print("[1] 正式 TLS 健康检查")
        status, body = health()
        check("/healthz 200 且 tls=true", status == 200 and '"tls": true' in body
              or '"tls":true' in body, body)

        print("[2] systemd 服务状态")
        code, output = wsl("systemctl --user is-active fileserver-cloud")
        check("服务处于 active", output.strip() == "active", output)

        print("[3] 实时推送 1 MiB")
        node_b.start()
        payload = os.urandom(1024 * 1024 + 777)
        src = os.path.join(WORK, "big.bin")
        write_file(src, payload)
        digest = hashlib.sha256(payload).hexdigest()
        code, text = node_a.run(["--to-sn", SN_B, "--send", src + "=deploy/big.bin"])
        check("推送退出码 0", code == 0, text[-400:])
        check("接收端 SHA-256 一致", wait_file(node_b.path("deploy", "big.bin"), digest))

        print("[4] 并发 4 条通道")
        specs = []
        digests = {}
        for index in range(4):
            data = os.urandom(300 * 1024 + index * 131)
            path = os.path.join(WORK, "c%d.bin" % index)
            write_file(path, data)
            digests["c%d.bin" % index] = hashlib.sha256(data).hexdigest()
            specs += ["--send", path + "=deploy/c%d.bin" % index]
        code, text = node_a.run(["--to-sn", SN_B, "--max-outbound", "4"] + specs)
        ok = code == 0
        for name, value in digests.items():
            ok = ok and wait_file(node_b.path("deploy", name), value)
        check("并发推送全部到达", ok, text[-400:])

        print("[5] 实时拉取")
        pull_data = os.urandom(400 * 1024)
        pull_digest = hashlib.sha256(pull_data).hexdigest()
        write_file(node_b.path("share", "from-b.bin"), pull_data)
        code, text = node_a.run(["--to-sn", SN_B, "--pull",
                                 "share/from-b.bin=" + os.path.join(WORK, "pulled.bin")])
        check("拉取退出码 0", code == 0, text[-400:])
        check("拉取内容一致",
              os.path.exists(os.path.join(WORK, "pulled.bin"))
              and sha256_of(os.path.join(WORK, "pulled.bin")) == pull_digest)

        print("[6] 目标离线 → 暂存 → 上线取回")
        node_b.stop()
        time.sleep(1.5)
        spool_data = os.urandom(512 * 1024)
        spool_src = os.path.join(WORK, "spool.bin")
        write_file(spool_src, spool_data)
        spool_digest = hashlib.sha256(spool_data).hexdigest()
        code, text = node_a.run(["--to-sn", SN_B, "--send", spool_src + "=deploy/spool.bin"])
        check("离线推送进入暂存", code == 0 and "SPOOL" in text, text[-500:])
        node_b.start()
        check("上线后自动取回", wait_file(node_b.path("deploy", "spool.bin"), spool_digest, 120))

        print("[7] systemd 重启服务后自动重连")
        before = read_log(node_b.log_path).count("CLOUD_READY")
        wsl("systemctl --user restart fileserver-cloud")
        reconnected = wait_log(node_b.log_path, "CLOUD_READY", 60, before + 1)
        check("节点重连并重新上线", reconnected, node_b.log_path)
        after_src = os.path.join(WORK, "after.bin")
        after_data = os.urandom(64 * 1024)
        write_file(after_src, after_data)
        after_digest = hashlib.sha256(after_data).hexdigest()
        code, text = node_a.run(["--to-sn", SN_B, "--send", after_src + "=deploy/after.bin"])
        check("重连后推送成功",
              code == 0 and wait_file(node_b.path("deploy", "after.bin"), after_digest),
              text[-400:])

        print("[8] 错误令牌被拒")
        bad = Node("bad", SN_A, "fst_invalid_token", 0)
        bad.src = os.path.join(WORK, "bad.bin")
        write_file(bad.src, b"x" * 4096)
        log = open(bad.log_path, "ab")
        proc = subprocess.Popen(bad.args(["--to-sn", SN_B, "--send", bad.src + "=x.bin"],
                                         listen_port=0),
                                stdout=log, stderr=subprocess.STDOUT)
        log.close()
        try:
            code = proc.wait(timeout=90)
        except subprocess.TimeoutExpired:
            stop_process(proc)
            code = -1
        text = read_log(bad.log_path)
        check("错误令牌任务失败", code != 0, "exit=%s" % code)
        check("日志出现 unauthorized", "unauthorized" in text, text[-300:])

        print("[9] ACL 拒绝未授权方向")
        # 只配置了 A→B，B→A 应被云端拒绝；一次性进程会抢占 B 的在线会话，测完恢复。
        node_b.stop()
        wrong_src = os.path.join(WORK, "wrong_dir.bin")
        write_file(wrong_src, os.urandom(64 * 1024))
        code, text = node_b.run(["--to-sn", SN_A, "--send",
                                 wrong_src + "=intrude/wrong.bin"], timeout=90)
        check("未授权方向推送失败", code != 0, "exit=%s" % code)
        check("日志出现 forbidden", "forbidden" in text, text[-400:])
        node_b.start()

        print("[10] 同 SN 双开 epoch 抢占")
        first = Node("A1", SN_A, token_a, PORT_A)
        first.start()
        second = Node("A2", SN_A, token_a, PORT_A + 2)
        second.start()
        check("旧连接收到 superseded",
              wait_log(first.log_path, "superseded", 30),
              read_log(first.log_path)[-400:])
        check("新连接保持 ready", "CLOUD_READY" in read_log(second.log_path))
        first.stop()
        second.stop()

        print("[11] 小文件批量（60 × 8 KiB）")
        specs = []
        digests = {}
        for index in range(60):
            data = os.urandom(8 * 1024)
            path = os.path.join(WORK, "small", "s%02d.bin" % index)
            write_file(path, data)
            digests["s%02d.bin" % index] = hashlib.sha256(data).hexdigest()
            specs += ["--send", path + "=batch/s%02d.bin" % index]
        code, text = node_a.run(["--to-sn", SN_B, "--max-outbound", "6", "--max-threads", "40"]
                                + specs, timeout=300)
        ok = code == 0
        for name, value in digests.items():
            ok = ok and os.path.exists(node_b.path("batch", name))
        check("60 个小文件全部到达", ok, text[-500:])
        body = metrics()
        check("/metrics 可读且含隧道计数",
              "fsrelay" in body or "channels" in body or "nodes_online" in body, body[:200])
    finally:
        node_a.stop()
        node_b.stop()
        stop_process(keepalive)

    print("\nP26 结果：通过 %d，失败 %d（工作目录 %s）" % (PASS, FAIL, WORK))
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
