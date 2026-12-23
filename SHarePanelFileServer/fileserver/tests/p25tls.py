#!/usr/bin/env python3
"""P25-TLS：云端中转的 TLS 链路验证（自签 CA + 证书钉扎 + 校验证书失败）。

覆盖：
  1. 自签 CA 签发的主机证书下，节点带 --cloud-ca 正常上线（隧道 + 暂存都为 TLS）
  2. 不带 --cloud-ca 的节点校验失败，无法 ready，任务失败
  3. 只给 --cloud-pin（不给 CA）也能上线：指纹匹配时放行
  4. TLS 下的暂存回退（目标离线）与上线取回

依赖：openssl 可执行文件（FireDaemon OpenSSL 或系统自带）。
"""

import hashlib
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

OPENSSL = shutil.which("openssl") or r"C:\Program Files\FireDaemon OpenSSL 4\bin\openssl.exe"

TUNNEL_PORT = 9730
SPOOL_PORT = 9731
ADMIN_PORT = 9732
PORT_B = 9604

SN_A = "FS-20261212-1122AA"
SN_B = "FS-20261212-3344BB"

WORK = tempfile.mkdtemp(prefix="p25tls-")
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


def wait_file(path, expected_sha, timeout=90.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            try:
                with open(path, "rb") as handle:
                    if hashlib.sha256(handle.read()).hexdigest() == expected_sha:
                        return True
            except OSError:
                pass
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


def make_certs():
    cert_dir = os.path.join(WORK, "certs")
    os.makedirs(cert_dir, exist_ok=True)
    ca_key = os.path.join(cert_dir, "ca.key")
    ca_crt = os.path.join(cert_dir, "ca.crt")
    srv_key = os.path.join(cert_dir, "server.key")
    srv_csr = os.path.join(cert_dir, "server.csr")
    srv_crt = os.path.join(cert_dir, "server.crt")
    ext = os.path.join(cert_dir, "san.ext")
    write_file(ext, (
        "basicConstraints=critical,CA:FALSE\n"
        "keyUsage=critical,digitalSignature,keyEncipherment\n"
        "extendedKeyUsage=serverAuth\n"
        "subjectAltName=DNS:localhost,IP:127.0.0.1\n").encode("utf-8"))
    cnf = os.path.join(cert_dir, "openssl.cnf")
    write_file(cnf, (
        "[req]\n"
        "distinguished_name = dn\n"
        "prompt = no\n"
        "[dn]\n"
        "CN = p25\n").encode("utf-8"))
    env = dict(os.environ)
    env["OPENSSL_CONF"] = cnf
    common = ["-batch", "-nodes"]
    subprocess.run([OPENSSL, "req", "-x509", "-newkey", "rsa:2048", "-days", "2",
                    "-keyout", ca_key, "-out", ca_crt, "-subj", "/CN=P25-Test-CA",
                    "-addext", "basicConstraints=critical,CA:TRUE",
                    "-addext", "keyUsage=critical,keyCertSign,cRLSign,digitalSignature"]
                   + common, check=True, capture_output=True, env=env)
    subprocess.run([OPENSSL, "req", "-newkey", "rsa:2048", "-keyout", srv_key,
                    "-out", srv_csr, "-subj", "/CN=localhost"] + common,
                   check=True, capture_output=True, env=env)
    subprocess.run([OPENSSL, "x509", "-req", "-in", srv_csr, "-CA", ca_crt, "-CAkey", ca_key,
                    "-CAcreateserial", "-days", "2", "-extfile", ext, "-out", srv_crt],
                   check=True, capture_output=True, env=env)
    digest = subprocess.run([OPENSSL, "x509", "-in", srv_crt, "-noout", "-fingerprint", "-sha256"],
                            check=True, capture_output=True, text=True, env=env).stdout
    pin = digest.split("=", 1)[1].strip().replace(":", "").lower()
    return ca_crt, srv_crt, srv_key, pin


class Cloud:
    def __init__(self, cert, key):
        self.dir = os.path.join(WORK, "cloud")
        os.makedirs(self.dir, exist_ok=True)
        self.cert = cert
        self.key = key
        self.proc = None
        self.tokens = {}

    def cli(self, *args):
        return subprocess.run([CLOUD_BIN, "--data-dir", self.dir] + list(args),
                              capture_output=True, text=True, timeout=60)

    def register(self, sn):
        result = self.cli("--add-node", sn, "--name", "TLS-" + sn[-4:])
        if result.returncode != 0:
            raise RuntimeError("登记失败：%s" % result.stderr)
        text = result.stdout
        token = text[text.rindex("：") + 1:].strip()
        self.tokens[sn] = token

    def start(self):
        log = open(os.path.join(self.dir, "cloud.log"), "ab")
        self.proc = subprocess.Popen(
            [CLOUD_BIN, "--data-dir", self.dir, "--allow-all",
             "--cert", self.cert, "--key", self.key,
             "--tunnel-port", str(TUNNEL_PORT), "--spool-port", str(SPOOL_PORT),
             "--admin-port", str(ADMIN_PORT), "--heartbeat", "2000"],
            stdout=log, stderr=subprocess.STDOUT)
        log.close()
        deadline = time.time() + 20
        while time.time() < deadline:
            try:
                with socket.create_connection(("127.0.0.1", TUNNEL_PORT), timeout=1):
                    return
            except OSError:
                time.sleep(0.2)
        raise RuntimeError("云端 TLS 端口未就绪")

    def stop(self):
        stop_process(self.proc)
        self.proc = None


def node_args(name, sn, cloud, extra=(), listen_port=0, with_ca=True, pin=None):
    store = os.path.join(WORK, name)
    os.makedirs(os.path.join(store, ".fileserver"), exist_ok=True)
    write_file(os.path.join(store, ".fileserver", "node.json"),
               json.dumps({"sn": sn, "name": name}).encode("utf-8"))
    args = [NODE_BIN, "--store-dir", store, "--listen-port", str(listen_port),
            "--http-port", "0", "--discovery-port", "0",
            "--cloud-url", "fstls://127.0.0.1:%d" % TUNNEL_PORT,
            "--cloud-token", cloud.tokens[sn],
            "--cloud-connect-timeout", "6", "--cloud-spool-drain", "3", "--retries", "0"]
    if with_ca:
        args += ["--cloud-ca", os.path.join(WORK, "certs", "ca.crt")]
    if pin:
        args += ["--cloud-pin", pin]
    return args + list(extra)


def main():
    if not os.path.exists(OPENSSL):
        print("跳过：未找到 openssl 可执行文件")
        return 0
    print("P25-TLS 云端 TLS 链路测试（工作目录 %s）" % WORK)
    ca_crt, srv_crt, srv_key, pin = make_certs()
    cloud = Cloud(srv_crt, srv_key)
    cloud.register(SN_A)
    cloud.register(SN_B)
    cloud.start()
    node_b_proc = None
    try:
        print("[1] 带 CA 的节点经 TLS 上线")
        log_b = open(os.path.join(WORK, "B.log"), "ab")
        node_b_proc = subprocess.Popen(
            node_args("B", SN_B, cloud, listen_port=PORT_B), stdout=log_b, stderr=subprocess.STDOUT)
        log_b.close()
        check("TLS 握手成功并 ready",
              wait_log(os.path.join(WORK, "B.log"), "CLOUD_READY", 30))
        check("日志标注 TLS", "TLS" in read_log(os.path.join(WORK, "B.log")))

        print("[2] TLS 下实时推送")
        payload = os.urandom(300 * 1024)
        src = os.path.join(WORK, "tls.bin")
        write_file(src, payload)
        digest = hashlib.sha256(payload).hexdigest()
        log_a = open(os.path.join(WORK, "A.log"), "ab")
        proc = subprocess.Popen(node_args("A", SN_A, cloud,
                                          extra=["--to-sn", SN_B, "--send", src + "=tls/tls.bin"]),
                                stdout=log_a, stderr=subprocess.STDOUT)
        log_a.close()
        try:
            code = proc.wait(timeout=90)
        except subprocess.TimeoutExpired:
            stop_process(proc)
            code = -1
        check("TLS 推送退出码 0", code == 0, read_log(os.path.join(WORK, "A.log"))[-400:])
        check("接收端内容一致",
              wait_file(os.path.join(WORK, "B", "tls", "tls.bin"), digest))

        print("[3] 未信任 CA 的节点被拒")
        log_c = open(os.path.join(WORK, "C.log"), "ab")
        proc = subprocess.Popen(node_args("C", SN_A, cloud, with_ca=False,
                                          extra=["--to-sn", SN_B, "--send", src + "=tls/bad.bin"]),
                                stdout=log_c, stderr=subprocess.STDOUT)
        log_c.close()
        try:
            code = proc.wait(timeout=90)
        except subprocess.TimeoutExpired:
            stop_process(proc)
            code = -1
        text = read_log(os.path.join(WORK, "C.log"))
        check("校验失败时任务失败", code != 0, "exit=%s" % code)
        check("日志出现 TLS 校验失败", "TLS" in text or "SSL" in text, text[-300:])

        print("[4] 证书钉扎（不给 CA，只给指纹）")
        log_d = open(os.path.join(WORK, "D.log"), "ab")
        proc = subprocess.Popen(node_args("D", SN_A, cloud, with_ca=False, pin=pin,
                                          extra=["--to-sn", SN_B, "--send", src + "=tls/pin.bin"]),
                                stdout=log_d, stderr=subprocess.STDOUT)
        log_d.close()
        try:
            code = proc.wait(timeout=90)
        except subprocess.TimeoutExpired:
            stop_process(proc)
            code = -1
        check("指纹匹配后推送成功",
              code == 0 and wait_file(os.path.join(WORK, "B", "tls", "pin.bin"), digest),
              read_log(os.path.join(WORK, "D.log"))[-400:])

        print("[5] TLS 下的暂存回退与取回")
        stop_process(node_b_proc)
        node_b_proc = None
        time.sleep(1.5)
        spool_data = os.urandom(200 * 1024)
        spool_src = os.path.join(WORK, "spool.bin")
        write_file(spool_src, spool_data)
        spool_digest = hashlib.sha256(spool_data).hexdigest()
        log_e = open(os.path.join(WORK, "E.log"), "ab")
        proc = subprocess.Popen(node_args("E", SN_A, cloud,
                                          extra=["--to-sn", SN_B, "--send",
                                                 spool_src + "=tls/spool.bin"]),
                                stdout=log_e, stderr=subprocess.STDOUT)
        log_e.close()
        try:
            code = proc.wait(timeout=90)
        except subprocess.TimeoutExpired:
            stop_process(proc)
            code = -1
        check("TLS 暂存上传成功",
              code == 0 and "SPOOL" in read_log(os.path.join(WORK, "E.log")),
              read_log(os.path.join(WORK, "E.log"))[-400:])
        log_b2 = open(os.path.join(WORK, "B.log"), "ab")
        node_b_proc = subprocess.Popen(
            node_args("B", SN_B, cloud, listen_port=PORT_B), stdout=log_b2,
            stderr=subprocess.STDOUT)
        log_b2.close()
        check("上线后经 TLS 取回暂存对象",
              wait_file(os.path.join(WORK, "B", "tls", "spool.bin"), spool_digest))
    finally:
        stop_process(node_b_proc)
        cloud.stop()

    print("\nP25-TLS 结果：通过 %d，失败 %d（工作目录 %s）" % (PASS, FAIL, WORK))
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
