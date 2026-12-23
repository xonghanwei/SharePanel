#!/usr/bin/env python3
"""P8 端到端验收：HMAC-SHA256 握手鉴权（--auth-key，不含 TLS）。

覆盖：未启用鉴权回归、同密钥推拉、缺密钥/错密钥被拒、客户端单向配置告警、
      手工握手正确/错误 MAC、直接发 req 被拒、nonce 随机、鉴权 + 块级续传、
      鉴权 + 目录同步（op=list）、--auth-key 参数校验。

只依赖 Python 标准库。运行：python fileserver/tests/p8test.py
"""

import hashlib
import hmac
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import uuid
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SERVER_EXE = os.path.join(ROOT, "bin", "FileServer.exe")

CHUNK = 64 * 1024
BLOCK = 1024 * 1024
KEY = "correct-horse-battery-staple"
results = []

SUMMARY_RE = re.compile(
    r"\[SUMMARY\] tasks=(\d+) ok=(\d+) failed=(\d+) skipped=(\d+) bytes=(\d+) "
    r"elapsed=([\d.]+)s exit=(\d+)"
)


def record(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS " if ok else "FAIL ") + name + (("  -> " + detail) if detail else ""))


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def new_id():
    return "fs-" + uuid.uuid4().hex[:8]


def auth_mac(key, nonce):
    return hmac.new(key.encode("utf-8"), ("fsauth1:" + nonce).encode("ascii"),
                    hashlib.sha256).hexdigest()


def free_port():
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.bind(("127.0.0.1", 0))
    port = sock.getsockname()[1]
    sock.close()
    return port


def wait_port(port, timeout=15.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.3):
                return True
        except OSError:
            time.sleep(0.05)
    return False


def stop_process(proc):
    if proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def start_listener(port, store, extra=()):
    log_path = store.rstrip("\\/") + ".log"
    log = open(log_path, "w", encoding="utf-8", errors="replace")
    proc = subprocess.Popen(
        [SERVER_EXE, "--listen-port", str(port), "--listen-address", "127.0.0.1",
         "--store-dir", store, *extra],
        stdout=log, stderr=subprocess.STDOUT, text=True)
    if not wait_port(port, 15.0):
        stop_process(proc)
        raise RuntimeError("监听端口未就绪：%d" % port)
    return proc


def run_client(args, timeout=180):
    return subprocess.run(
        [SERVER_EXE, "--listen-port", "0", *args],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding="utf-8", errors="replace", timeout=timeout)


def summary_of(output):
    match = SUMMARY_RE.search(output)
    if not match:
        return None
    keys = ["tasks", "ok", "failed", "skipped", "bytes", "elapsed", "exit"]
    return dict(zip(keys, match.groups()))


class Conn:
    def __init__(self, port, timeout=30):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.buf = b""

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def send_line(self, obj):
        self.sock.sendall(json.dumps(obj, separators=(",", ":")).encode("utf-8") + b"\n")

    def recv_line(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("connection closed while reading control line")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8"))

    def send_data(self, seq, offset, payload):
        header = {"t": "data", "seq": seq, "offset": offset, "len": len(payload),
                  "crc32": format(zlib.crc32(payload) & 0xFFFFFFFF, "08x")}
        self.send_line(header)
        self.sock.sendall(payload)


def hello(conn, sid, key, mac_override=None):
    """完成 hello / auth 握手，返回 (ok, 服务端最终帧)。"""
    conn.send_line({"t": "hello", "v": 3, "id": sid, "auth": True})
    frame = conn.recv_line()
    if frame.get("t") != "auth":
        return False, frame
    if frame.get("alg") != "hmac-sha256":
        return False, frame
    mac = mac_override if mac_override is not None else auth_mac(key, frame.get("nonce", ""))
    conn.send_line({"t": "auth", "id": sid, "mac": mac})
    final = conn.recv_line()
    return final.get("t") == "hello_ok", final


def push_with_auth(port, path, data, key, mac_override=None):
    sid = new_id()
    digest = sha256(data)
    conn = Conn(port)
    try:
        ok, frame = hello(conn, sid, key, mac_override)
        if not ok:
            return frame
        conn.send_line({
            "t": "req", "v": 3, "id": sid, "op": "send", "path": path,
            "size": len(data), "sha256": digest, "offset": 0,
            "resume": True, "overwrite": True, "chunk": CHUNK,
        })
        ready = conn.recv_line()
        if ready.get("t") != "ready":
            return ready
        seq = 0
        offset = 0
        while offset < len(data):
            piece = data[offset:offset + CHUNK]
            seq += 1
            conn.send_data(seq, offset, piece)
            offset += len(piece)
        conn.send_line({"t": "done", "id": sid, "size": len(data), "sha256": digest,
                        "frames": seq})
        return conn.recv_line()
    finally:
        conn.close()


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p8-")
    secure_store = os.path.join(base, "secure")
    open_store = os.path.join(base, "open")
    client_store = os.path.join(base, "client")
    for path in (secure_store, open_store, client_store):
        os.makedirs(path, exist_ok=True)

    port = free_port()
    open_port = free_port()
    server = start_listener(port, secure_store,
                            ("--max-inbound", "8", "--max-outbound", "4", "--auth-key", KEY))
    plain = start_listener(open_port, open_store,
                           ("--max-inbound", "4", "--max-outbound", "4"))
    host_args = ["--host", "127.0.0.1", "--port", str(port), "--store-dir", client_store]

    try:
        data = bytes((i * 91 + 7) & 0xFF for i in range(3 * 1024 * 1024 + 123))

        # ---------- A1 未启用鉴权（默认）回归 ----------
        plain_data = os.urandom(200 * 1024)
        src = os.path.join(base, "plain.bin")
        with open(src, "wb") as handle:
            handle.write(plain_data)
        proc = run_client(["--host", "127.0.0.1", "--port", str(open_port),
                           "--store-dir", client_store,
                           "--send", src + "=plain.bin"])
        target = os.path.join(open_store, "plain.bin")
        ok = (proc.returncode == 0 and os.path.exists(target)
              and sha256_file(target) == sha256(plain_data)
              and "鉴权" not in proc.stdout)
        record("A1 未启用鉴权时行为不变", ok, "rc=%s" % proc.returncode)

        # ---------- A2 相同密钥：推送 + 拉取 ----------
        src = os.path.join(base, "a2.bin")
        with open(src, "wb") as handle:
            handle.write(data)
        pull_dst = os.path.join(client_store, "a2-local.bin")
        push_proc = run_client([*host_args, "--auth-key", KEY, "--send", src + "=a2.bin"])
        pull_proc = run_client([*host_args, "--auth-key", KEY, "--pull", "a2.bin=" + pull_dst])
        push_summary = summary_of(push_proc.stdout)
        pull_summary = summary_of(pull_proc.stdout)
        ok = (push_proc.returncode == 0 and pull_proc.returncode == 0
              and push_summary is not None and push_summary["ok"] == "1"
              and pull_summary is not None and pull_summary["ok"] == "1"
              and os.path.exists(os.path.join(secure_store, "a2.bin"))
              and sha256_file(os.path.join(secure_store, "a2.bin")) == sha256(data)
              and sha256_file(pull_dst) == sha256(data)
              and "鉴权通过" in push_proc.stdout and "鉴权通过" in pull_proc.stdout)
        record("A2 同密钥推送+拉取", ok,
               "push=%s pull=%s" % (push_proc.returncode, pull_proc.returncode))

        # ---------- A3 服务端要求鉴权、客户端未配置 ----------
        src3 = os.path.join(base, "a3.bin")
        with open(src3, "wb") as handle:
            handle.write(b"no-key" * 1000)
        proc = run_client([*host_args, "--send", src3 + "=a3.bin"])
        ok = (proc.returncode == 3 and "unauthorized" in proc.stdout
              and not os.path.exists(os.path.join(secure_store, "a3.bin")))
        record("A3 缺少 --auth-key 被拒", ok,
               "rc=%s has_unauthorized=%s" % (proc.returncode, "unauthorized" in proc.stdout))

        # ---------- A4 密钥不匹配 ----------
        proc = run_client([*host_args, "--auth-key", "wrong-secret-at-least-8",
                           "--send", src3 + "=a4.bin"])
        ok = (proc.returncode == 3 and "unauthorized" in proc.stdout
              and not os.path.exists(os.path.join(secure_store, "a4.bin")))
        record("A4 密钥不匹配被拒", ok, "rc=%s" % proc.returncode)

        # ---------- A5 客户端带密钥、服务端未启用 ----------
        src5 = os.path.join(base, "a5.bin")
        payload5 = os.urandom(64 * 1024)
        with open(src5, "wb") as handle:
            handle.write(payload5)
        proc = run_client(["--host", "127.0.0.1", "--port", str(open_port),
                           "--store-dir", client_store, "--auth-key", KEY,
                           "--send", src5 + "=a5.bin"])
        target5 = os.path.join(open_store, "a5.bin")
        ok = (proc.returncode == 0 and os.path.exists(target5)
              and sha256_file(target5) == sha256(payload5)
              and "对端未启用鉴权" in proc.stdout)
        record("A5 单向配置告警后继续", ok, "rc=%s" % proc.returncode)

        # ---------- A6 手工握手：正确 MAC 通过、错误 MAC 被拒 ----------
        small = os.urandom(32 * 1024)
        reply = push_with_auth(port, "a6-ok.bin", small, KEY)
        ok = (reply.get("t") == "ok"
              and sha256_file(os.path.join(secure_store, "a6-ok.bin")) == sha256(small))
        reply_bad = push_with_auth(port, "a6-bad.bin", small, KEY, mac_override="00" * 32)
        ok = ok and reply_bad.get("t") == "error" and reply_bad.get("code") == "unauthorized"
        ok = ok and not os.path.exists(os.path.join(secure_store, "a6-bad.bin"))
        record("A6 手工握手 MAC 校验", ok, "ok=%s bad=%s" % (reply.get("t"), reply_bad))

        # ---------- A7 跳过 hello 直接发 req ----------
        conn = Conn(port)
        try:
            conn.send_line({
                "t": "req", "v": 3, "id": new_id(), "op": "send", "path": "a7.bin",
                "size": 4, "sha256": sha256(b"a7!!"), "offset": 0,
                "resume": True, "overwrite": True, "chunk": CHUNK,
            })
            frame = conn.recv_line()
        finally:
            conn.close()
        ok = (frame.get("t") == "error" and frame.get("code") == "unauthorized"
              and not os.path.exists(os.path.join(secure_store, "a7.bin")))
        record("A7 直接发 req 被拒", ok, "frame=%s" % frame)

        # ---------- A8 nonce 每次连接不同 ----------
        nonces = []
        for _ in range(2):
            conn = Conn(port)
            try:
                conn.send_line({"t": "hello", "v": 3, "id": new_id(), "auth": True})
                frame = conn.recv_line()
                nonces.append(frame.get("nonce", ""))
            finally:
                conn.close()
        ok = (len(set(nonces)) == 2 and all(len(n) == 32 for n in nonces)
              and all(all(ch in "0123456789abcdef" for ch in n) for n in nonces))
        record("A8 nonce 随机且为十六进制", ok, "nonces=%s" % nonces)

        # ---------- A9 鉴权 + 块级续传 ----------
        big = bytes((i * 17 + 3) & 0xFF for i in range(5 * BLOCK + 4096))
        src9 = os.path.join(base, "a9.bin")
        with open(src9, "wb") as handle:
            handle.write(big)
        # 预置前两块完成：服务端应按位图只补缺失块，客户端输出块级续传日志。
        with open(os.path.join(secure_store, "a9.bin.part"), "wb") as handle:
            handle.write(big[:2 * BLOCK])
        with open(os.path.join(secure_store, "a9.bin.part.meta"), "w", encoding="utf-8") as handle:
            json.dump({"v": 3, "size": len(big), "sha256": sha256(big), "chunk": CHUNK,
                       "verified": 2 * BLOCK, "block": BLOCK, "blocks": "03",
                       "updated": "2026-11-09T00:00:00Z"}, handle)
        proc = run_client([*host_args, "--auth-key", KEY, "--send", src9 + "=a9.bin"])
        target9 = os.path.join(secure_store, "a9.bin")
        ok = (proc.returncode == 0 and os.path.exists(target9)
              and sha256_file(target9) == sha256(big)
              and "鉴权通过" in proc.stdout and "块级续传" in proc.stdout)
        ok = ok and not os.path.exists(target9 + ".part") and not os.path.exists(target9 + ".part.meta")
        record("A9 鉴权 + 块级续传", ok,
               "rc=%s block_line=%s" % (proc.returncode, "块级续传" in proc.stdout))

        # ---------- A10 鉴权 + 目录同步（含 op=list） ----------
        tree = os.path.join(base, "tree")
        os.makedirs(os.path.join(tree, "sub"), exist_ok=True)
        files = {"one.bin": os.urandom(150 * 1024), "sub/two.bin": os.urandom(40 * 1024)}
        for rel, payload in files.items():
            with open(os.path.join(tree, rel), "wb") as handle:
                handle.write(payload)
        local_root = os.path.join(client_store, "pulled-tree")
        push_dir_proc = run_client([*host_args, "--auth-key", KEY,
                                    "--send-dir", tree + "=auth-tree"])
        pull_dir_proc = run_client([*host_args, "--auth-key", KEY,
                                    "--pull-dir", "auth-tree=" + local_root])
        push_summary = summary_of(push_dir_proc.stdout)
        pull_summary = summary_of(pull_dir_proc.stdout)
        ok = (push_dir_proc.returncode == 0 and pull_dir_proc.returncode == 0
              and push_summary is not None and push_summary["ok"] == "2"
              and pull_summary is not None and pull_summary["ok"] == "2")
        if ok:
            for rel, payload in files.items():
                remote = os.path.join(secure_store, "auth-tree", rel)
                local = os.path.join(local_root, rel)
                ok = (ok and os.path.exists(remote) and sha256_file(remote) == sha256(payload)
                      and os.path.exists(local) and sha256_file(local) == sha256(payload))
        record("A10 鉴权 + 目录同步", ok,
               "push=%s pull=%s" % (push_dir_proc.returncode, pull_dir_proc.returncode))

        # ---------- A11 --auth-key 参数校验 ----------
        proc = run_client(["--auth-key", "short", "--send", src3 + "=a11.bin"])
        ok = proc.returncode == 1 and "auth-key" in proc.stdout
        record("A11 --auth-key 过短被拒", ok, "rc=%s" % proc.returncode)

    finally:
        stop_process(server)
        stop_process(plain)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP8 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
