#!/usr/bin/env python3
"""P7 端到端验收：块级位图续传（协议 v3）。

覆盖：v3 全量、空洞续传、跨块非法帧、位图损坏自愈、元数据不匹配重置、
      客户端位图提示被采纳/被忽略、v2 兼容、空文件。

只依赖 Python 标准库。运行：python fileserver/tests/p7test.py
"""

import datetime
import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import uuid
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SERVER_EXE = os.path.join(ROOT, "bin", "FileServer.exe")

CHUNK = 64 * 1024
BLOCK = 1024 * 1024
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


def bitmap_hex(size, block, complete):
    count = (size + block - 1) // block
    bits = bytearray((count + 7) // 8)
    for index in complete:
        bits[index // 8] |= 1 << (index % 8)
    return bits.hex()


def bit_of(hex_text, index):
    raw = bytes.fromhex(hex_text)
    byte = index // 8
    if byte >= len(raw):
        return False
    return bool(raw[byte] & (1 << (index % 8)))


def write_part(path, data, block, complete):
    """构造带空洞的 .part：完成块写正确数据，空洞写 0xAA 垃圾。"""
    total = len(data)
    chunks = []
    with open(path, "wb") as handle:
        for index in range((total + block - 1) // block):
            start = index * block
            end = min(start + block, total)
            if index in complete:
                handle.write(data[start:end])
            else:
                handle.write(b"\xAA" * (end - start))
            chunks.append(end - start)
    return chunks


def write_meta(final_path, size, digest, block, complete, chunk=CHUNK, bad_blocks=None):
    contiguous = 0
    index = 0
    while index in complete:
        contiguous = min((index + 1) * block, size)
        index += 1
    meta = {
        "v": 3,
        "size": size,
        "sha256": digest,
        "chunk": chunk,
        "verified": contiguous,
        "block": block,
        "blocks": bad_blocks if bad_blocks is not None else bitmap_hex(size, block, complete),
        "updated": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    }
    with open(final_path + ".part.meta", "w", encoding="utf-8") as handle:
        json.dump(meta, handle)


def read_meta(final_path):
    with open(final_path + ".part.meta", "r", encoding="utf-8") as handle:
        return json.load(handle)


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

    def send_block(self, seq, data, block, index, chunk=CHUNK):
        start = index * block
        end = min(start + block, len(data))
        pos = start
        while pos < end:
            piece = data[pos:min(pos + chunk, end)]
            seq += 1
            self.send_data(seq, pos, piece)
            pos += len(piece)
        return seq


def send_request(conn, op, path, size, digest, offset=0, version=3, blocks="", block=0,
                 msize=0, msha="", resume=True, overwrite=True):
    request = {
        "t": "req", "v": version, "id": new_id(), "op": op, "path": path,
        "size": size, "sha256": digest, "offset": offset,
        "resume": resume, "overwrite": overwrite, "chunk": CHUNK,
    }
    if blocks:
        request.update({"blocks": blocks, "block": block, "msize": msize, "msha": msha})
    conn.send_line(request)
    return request["id"]


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p7-")
    store = os.path.join(base, "store")
    local_store = os.path.join(base, "local")
    os.makedirs(store, exist_ok=True)
    os.makedirs(local_store, exist_ok=True)
    port = free_port()
    server = start_listener(port, store, ("--max-inbound", "4", "--max-outbound", "4"))
    server_log = store.rstrip("\\/") + ".log"

    try:
        data = bytes((i * 37 + 11) & 0xFF for i in range(8 * BLOCK))

        # C1 v3 全量推送：ready 必须带 v=3 / block=1MiB / 全零位图
        conn = Conn(port)
        digest = sha256(data)
        sid = send_request(conn, "send", "c1.bin", len(data), digest, version=3)
        ready = conn.recv_line()
        ok_ready = (ready.get("t") == "ready" and ready.get("v") == 3
                    and int(ready.get("block", 0)) == BLOCK
                    and ready.get("offset") == 0
                    and ready.get("blocks") == "00" * ((len(data) // BLOCK + 7) // 8))
        seq = 0
        for index in range(len(data) // BLOCK):
            seq = conn.send_block(seq, data, BLOCK, index)
        conn.send_line({"t": "done", "id": sid, "size": len(data), "sha256": digest,
                        "frames": seq})
        reply = conn.recv_line()
        conn.close()
        final = os.path.join(store, "c1.bin")
        record("C1 v3 全量推送：ready 带块位图、提交成功",
               ok_ready and reply.get("t") == "ok"
               and os.path.exists(final) and sha256_file(final) == digest
               and not os.path.exists(final + ".part"),
               "ready=%s reply=%s" % (ok_ready, reply.get("t")))

        # C2 空洞续传：人工构造仅第 4 块缺失，只应补块 4
        remote2 = "c2.bin"
        final2 = os.path.join(store, remote2)
        complete = {0, 1, 2, 3, 5, 6, 7}
        write_part(final2 + ".part", data, BLOCK, complete)
        write_meta(final2, len(data), digest, BLOCK, complete)

        conn = Conn(port)
        sid = send_request(conn, "send", remote2, len(data), digest, version=3)
        ready = conn.recv_line()
        blocks = ready.get("blocks", "")
        hint_ok = (ready.get("t") == "ready" and hooks_ok(blocks, complete)
                   and ready.get("offset") == 4 * BLOCK)
        seq = conn.send_block(0, data, BLOCK, 4)
        conn.send_line({"t": "done", "id": sid, "size": len(data), "sha256": digest,
                        "frames": seq})
        reply = conn.recv_line()
        conn.close()
        log_text = open(server_log, encoding="utf-8", errors="replace").read()
        record("C2 空洞续传：ready 位图保留空洞、只补缺失块",
               hint_ok and reply.get("t") == "ok"
               and os.path.exists(final2) and sha256_file(final2) == digest
               and not os.path.exists(final2 + ".part")
               and "块级续传" in log_text,
               "offset=%s blocks=%s reply=%s" % (ready.get("offset"), blocks, reply.get("t")))

        # C3 跳过未完成块 → frame_corrupt，且不提交
        remote3 = "c3.bin"
        final3 = os.path.join(store, remote3)
        conn = Conn(port)
        digest3 = sha256(data)
        send_request(conn, "send", remote3, len(data), digest3, version=3)
        ready = conn.recv_line()
        seq = conn.send_block(0, data, BLOCK, 0)
        # 跳过块 1，直接发块 2 的首帧
        conn.send_data(seq + 1, 2 * BLOCK, data[2 * BLOCK:2 * BLOCK + CHUNK])
        reply = conn.recv_line()
        conn.close()
        record("C3 跨块乱序数据帧被拒绝且不提交",
               ready.get("t") == "ready" and reply.get("t") == "error"
               and reply.get("code") == "frame_corrupt"
               and not os.path.exists(final3),
               "code=%s" % reply.get("code"))

        # C4 位图损坏 → 自动重置为全零位图并全量传输
        remote4 = "c4.bin"
        final4 = os.path.join(store, remote4)
        write_part(final4 + ".part", data, BLOCK, {0, 1})
        write_meta(final4, len(data), digest, BLOCK, {0, 1}, bad_blocks="zzzz")
        conn = Conn(port)
        sid = send_request(conn, "send", remote4, len(data), digest, version=3)
        ready = conn.recv_line()
        reset_ok = ready.get("offset") == 0 and ready.get("blocks") == "00" * (len(data) // BLOCK // 8)
        seq = 0
        for index in range(len(data) // BLOCK):
            seq = conn.send_block(seq, data, BLOCK, index)
        conn.send_line({"t": "done", "id": sid, "size": len(data), "sha256": digest,
                        "frames": seq})
        reply = conn.recv_line()
        conn.close()
        record("C4 位图损坏：自愈为全量传输",
               reset_ok and reply.get("t") == "ok"
               and os.path.exists(final4) and sha256_file(final4) == digest,
               "offset=%s reply=%s" % (ready.get("offset"), reply.get("t")))

        # C5 元数据 sha 不匹配 → 忽略续传，offset=0
        remote5 = "c5.bin"
        final5 = os.path.join(store, remote5)
        write_part(final5 + ".part", data, BLOCK, {0, 1, 2})
        write_meta(final5, len(data), "0" * 64, BLOCK, {0, 1, 2})
        conn = Conn(port)
        send_request(conn, "send", remote5, len(data), digest, version=3)
        ready = conn.recv_line()
        conn.close()
        record("C5 元数据 SHA 不匹配：忽略续传从头开始",
               ready.get("t") == "ready" and ready.get("offset") == 0
               and ready.get("blocks", "").startswith("00"),
               "offset=%s" % ready.get("offset"))

        # C6 v3 全量拉取（真实服务端）
        remote6 = "c6.bin"
        write_file = os.path.join(store, remote6)
        with open(write_file, "wb") as handle:
            handle.write(data)
        local6 = os.path.join(local_store, "c6.bin")
        proc = run_client(["--host", "127.0.0.1", "--port", str(port),
                           "--store-dir", local_store, "--proto", "3",
                           "--pull", remote6 + "=" + local6])
        record("C6 v3 全量拉取：块位图链路端到端可用",
               proc.returncode == 0 and os.path.exists(local6)
               and sha256_file(local6) == digest
               and not os.path.exists(local6 + ".part"),
               "rc=%d" % proc.returncode)

        # C7 客户端把本地位图作为提示发给对端（Python 假服务端精确断言）
        remote7 = "c7.bin"
        local7 = os.path.join(local_store, "c7.bin")
        local7_data = data
        write_part(local7 + ".part", local7_data, BLOCK, complete)
        write_meta(local7, len(local7_data), digest, BLOCK, complete)
        pull_port = free_port()
        seen = {}

        def fake_pull_server():
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", pull_port))
            srv.listen(1)
            cli, _ = srv.accept()
            buf = b""

            def recv_line():
                nonlocal buf
                while b"\n" not in buf:
                    chunk = cli.recv(65536)
                    if not chunk:
                        raise EOFError("client closed")
                    buf += chunk
                line, buf = buf.split(b"\n", 1)
                return json.loads(line.decode("utf-8")), buf

            request, buf = recv_line()
            seen["blocks"] = request.get("blocks", "")
            seen["block"] = int(request.get("block", 0))
            seen["msize"] = int(request.get("msize", 0))
            seen["msha"] = request.get("msha", "")
            reply = {
                "t": "ready", "v": 3, "id": request["id"], "size": len(local7_data),
                "sha256": digest, "offset": 4 * BLOCK, "chunk": CHUNK,
                "block": BLOCK, "blocks": request.get("blocks", ""),
            }
            cli.sendall(json.dumps(reply, separators=(",", ":")).encode() + b"\n")
            seq = 0
            start = 4 * BLOCK
            end = start + BLOCK
            pos = start
            while pos < end:
                piece = local7_data[pos:min(pos + CHUNK, end)]
                seq += 1
                header = {"t": "data", "seq": seq, "offset": pos, "len": len(piece),
                          "crc32": format(zlib.crc32(piece) & 0xFFFFFFFF, "08x")}
                cli.sendall(json.dumps(header, separators=(",", ":")).encode() + b"\n")
                cli.sendall(piece)
                pos += len(piece)
            cli.sendall(json.dumps({"t": "done", "id": request["id"], "size": len(local7_data),
                                    "sha256": digest, "frames": seq},
                                   separators=(",", ":")).encode() + b"\n")
            recv_line()
            cli.close()
            srv.close()

        thread = threading.Thread(target=fake_pull_server, daemon=True)
        thread.start()
        proc = run_client(["--host", "127.0.0.1", "--port", str(pull_port),
                           "--store-dir", local_store, "--proto", "3", "--retries", "0",
                           "--pull", remote7 + "=" + local7])
        thread.join(timeout=30)
        record("C7 拉取提示：客户端上报位图，只接收缺失块",
               proc.returncode == 0 and os.path.exists(local7)
               and sha256_file(local7) == digest
               and seen.get("msize") == len(local7_data)
               and seen.get("msha") == digest
               and hooks_ok(seen.get("blocks", ""), complete)
               and "块级续传：本地已完成" in proc.stdout,
               "rc=%d seen=%s" % (proc.returncode, seen.get("msize")))

        # C8 过期提示（msha 不符）被服务端忽略 → ready 全零
        conn = Conn(port)
        stale = bitmap_hex(len(data), BLOCK, {0, 1, 2})
        send_request(conn, "pull", remote6, 0, "", offset=0, version=3,
                     blocks=stale, block=BLOCK, msize=len(data), msha="0" * 64)
        ready = conn.recv_line()
        conn.close()
        record("C8 过期位图提示被服务端忽略",
               ready.get("t") == "ready" and ready.get("offset") == 0
               and not bit_of(ready.get("blocks", ""), 0),
               "offset=%s" % ready.get("offset"))

        # C9 v2 兼容：ready 不带块位图（顺序续传）
        conn = Conn(port)
        send_request(conn, "send", "c9.bin", len(data), digest, version=2)
        ready = conn.recv_line()
        conn.close()
        record("C9 v2 兼容：ready 不携带块位图",
               ready.get("t") == "ready" and "blocks" not in ready
               and int(ready.get("offset", -1)) == 0,
               "keys=%s" % sorted(ready.keys()))

        # C10 空文件 v3 推拉
        empty = b""
        conn = Conn(port)
        sid = send_request(conn, "send", "c10-empty.bin", 0, sha256(empty), version=3)
        ready = conn.recv_line()
        conn.send_line({"t": "done", "id": sid, "size": 0, "sha256": sha256(empty),
                        "frames": 0})
        reply = conn.recv_line()
        conn.close()
        local10 = os.path.join(local_store, "c10-empty.bin")
        proc = run_client(["--host", "127.0.0.1", "--port", str(port),
                           "--store-dir", local_store, "--proto", "3",
                           "--pull", "c10-empty.bin=" + local10])
        record("C10 空文件 v3 推拉正常",
               ready.get("t") == "ready" and reply.get("t") == "ok"
               and proc.returncode == 0 and os.path.exists(local10)
               and os.path.getsize(local10) == 0,
               "push=%s pull_rc=%d" % (reply.get("t"), proc.returncode))

        # C11 客户端 --proto 2 对照：续传仍走顺序前缀
        local11 = os.path.join(local_store, "c6-v2.bin")
        proc = run_client(["--host", "127.0.0.1", "--port", str(port),
                           "--store-dir", local_store, "--proto", "2",
                           "--pull", remote6 + "=" + local11])
        record("C11 --proto 2 仍可正常拉取（顺序续传）",
               proc.returncode == 0 and os.path.exists(local11)
               and sha256_file(local11) == digest,
               "rc=%d" % proc.returncode)

    finally:
        stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\n%d/%d 通过" % (passed, len(results)))
    return 0 if passed == len(results) else 1


def hooks_ok(hex_text, complete):
    """位图应恰好覆盖 complete，且其它位为 0。"""
    total_bits = len(hex_text) * 4 if hex_text else 0
    for index in range(total_bits):
        if bit_of(hex_text, index) != (index in complete):
            return False
    return True


if __name__ == "__main__":
    sys.exit(main())
