#!/usr/bin/env python3
"""P27：云端「纯中继」形态验证。

验证调整后的默认定位：
  - 只监听中继隧道端口（9700）；暂存/指标与管理系统端口默认关闭
  - 不广播端点上下线（presence），不提供节点在线状态语义
  - 实时中转正常；目标离线时直接返回 target_offline（不做暂存兜底）
  - ready 中 spool.enabled=false

仅依赖 Python 标准库与 FileServerCloud 可执行文件。
"""

import hashlib
import hmac
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BIN = os.path.join(ROOT, "bin", "FileServerCloud.exe")
if not os.path.exists(BIN):
    BIN = os.path.join(ROOT, "bin", "FileServerCloud")

TUNNEL_PORT = 9750
SPOOL_PORT = 9751
ADMIN_PORT = 9752

SN_A = "FS-20261212-7700AA"
SN_B = "FS-20261212-7700BB"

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


class Stub:
    def __init__(self, sn, token):
        self.sn = sn
        self.token = token
        self.sock = socket.create_connection(("127.0.0.1", TUNNEL_PORT), timeout=10)
        self.buf = b""
        self.pending = []

    def send(self, header, payload=b""):
        self.sock.sendall(json.dumps(header, separators=(",", ":")).encode() + b"\n" + payload)

    def recv(self, timeout=10):
        deadline = time.time() + timeout
        while b"\n" not in self.buf:
            self.sock.settimeout(max(0.1, deadline - time.time()))
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("云端关闭连接")
            self.buf += chunk
        newline = self.buf.index(b"\n")
        header = json.loads(self.buf[:newline].decode())
        length = int(header.get("len", 0))
        while len(self.buf) < newline + 1 + length:
            self.sock.settimeout(max(0.1, deadline - time.time()))
            self.buf += self.sock.recv(65536)
        payload = self.buf[newline + 1:newline + 1 + length]
        self.buf = self.buf[newline + 1 + length:]
        return header, payload

    def wait_for(self, ftype, timeout=10):
        for index, item in enumerate(self.pending):
            if item[0].get("t") == ftype:
                return self.pending.pop(index)
        deadline = time.time() + timeout
        while time.time() < deadline:
            header, payload = self.recv(deadline - time.time())
            if header.get("t") == ftype:
                return header, payload
            self.pending.append((header, payload))
        raise TimeoutError("等待 %s 超时" % ftype)

    def handshake(self):
        self.send({"t": "hello", "sn": self.sn, "name": self.sn, "ver": "fsrelay/1",
                   "caps": ["relay"]})
        challenge, _ = self.wait_for("auth")
        mac = hmac.new(self.token.encode(),
                       ("fsrelay1:%s:%s:%s" % (self.sn, challenge["nonce"], challenge["ts"])).encode(),
                       hashlib.sha256).hexdigest()
        self.send({"t": "auth", "mac": mac, "ts": challenge["ts"]})
        ready, _ = self.wait_for("ready")
        return ready

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def main():
    work = tempfile.mkdtemp(prefix="fscloud-p27-")
    print("P27 纯中继形态验证（数据目录 %s）" % work)
    tokens = {}
    for sn in (SN_A, SN_B):
        result = subprocess.run([BIN, "--data-dir", work, "--add-node", sn, "--name", sn[-4:]],
                                capture_output=True, text=True, timeout=60)
        text = result.stdout
        tokens[sn] = text[text.rindex("：") + 1:].strip()

    log_path = os.path.join(work, "cloud.log")
    log = open(log_path, "wb")
    proc = subprocess.Popen(
        [BIN, "--data-dir", work, "--allow-plaintext", "--allow-all",
         "--tunnel-port", str(TUNNEL_PORT), "--spool-port", "0", "--admin-port", "0",
         "--heartbeat", "2000", "--dead-timeout", "8000"],
        stdout=log, stderr=subprocess.STDOUT)
    log.close()
    try:
        deadline = time.time() + 20
        while time.time() < deadline and not port_open(TUNNEL_PORT):
            time.sleep(0.2)

        print("[1] 端口暴露面")
        check("中继隧道端口在监听", port_open(TUNNEL_PORT))
        check("暂存/指标端口未监听", not port_open(SPOOL_PORT))
        check("管理端口未监听", not port_open(ADMIN_PORT))

        print("[2] ready 中不再声明暂存能力")
        node_a = Stub(SN_A, tokens[SN_A])
        ready = node_a.handshake()
        check("ready.spool.enabled=false", ready.get("spool", {}).get("enabled") is False,
              str(ready.get("spool")))

        node_b = Stub(SN_B, tokens[SN_B])
        node_b.handshake()

        print("[3] 默认不广播端点上下线")
        node_b.send({"t": "ping", "ts": int(time.time() * 1000)})
        seen_presence = False
        deadline = time.time() + 3
        while time.time() < deadline:
            try:
                header, _ = node_b.recv(1.0)
            except (TimeoutError, socket.timeout):
                break
            if header.get("t") == "presence":
                seen_presence = True
            if header.get("t") == "pong":
                break
        check("未收到 presence 广播", not seen_presence)

        print("[4] 实时中转仍可用")
        node_a.send({"t": "open", "cid": 1, "peer": SN_B, "op": "push", "path": "a.bin"})
        opened, _ = node_b.wait_for("open")
        node_b.send({"t": "open_ok", "cid": opened["cid"], "peer": SN_A, "epoch": ready["epoch"]})
        node_a.wait_for("open_ok")
        node_a.send({"t": "data", "cid": 1, "len": 4, "crc": "%08x" % (zlib.crc32(b"ping") & 0xFFFFFFFF)},
                    b"ping")
        header, payload = node_b.wait_for("data")
        check("双向通道可转发", payload == b"ping", str(header))

        print("[5] 目标离线直接失败（不做暂存兜底）")
        node_b.close()
        time.sleep(0.5)
        node_a.send({"t": "open", "cid": 9, "peer": SN_B, "op": "push", "path": "b.bin"})
        error, _ = node_a.wait_for("open_err")
        check("返回 target_offline", error.get("code") == "target_offline", str(error))

        print("[6] 启动日志声明纯中继")
        text = open(log_path, "r", encoding="utf-8", errors="replace").read()
        check("日志提示暂存端口已关闭", "暂存/指标端口已关闭" in text, text[-300:])
        check("日志提示管理端口未开启", "管理端口未开启" in text, text[-300:])
        node_a.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        shutil.rmtree(work, ignore_errors=True)

    print("\nP27 结果：通过 %d，失败 %d" % (PASS, FAIL))
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
