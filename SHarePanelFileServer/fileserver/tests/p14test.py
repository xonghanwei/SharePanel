#!/usr/bin/env python3
"""P14 端到端验收：块级续传多段并行（协议 v3 可选字段 par）。

覆盖：--parallel-blocks 参数校验、par 协商与上限钳制、并行补空洞、
      未协商时乱序仍被拒绝、并行非法帧（跨块/重复块/块内跳跃）、
      中断后并行续传、服务端并行下发（拉取）、端到端 CLI 并行收发、
      并行模式下的完整性校验仍生效。

只依赖 Python 标准库。运行：python fileserver/tests/p14test.py
"""

import datetime
import hashlib
import json
import os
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
results = []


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


def read_text(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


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


def run_client(args, timeout=240):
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
    with open(path, "wb") as handle:
        for index in range((len(data) + block - 1) // block):
            start = index * block
            end = min(start + block, len(data))
            handle.write(data[start:end] if index in complete else b"\xAA" * (end - start))


def write_meta(final_path, size, digest, block, complete, chunk=CHUNK):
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
        "blocks": bitmap_hex(size, block, complete),
        "updated": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    }
    with open(final_path + ".part.meta", "w", encoding="utf-8") as handle:
        json.dump(meta, handle)


class Conn:
    def __init__(self, port, timeout=60):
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

    def recv_exact(self, size):
        while len(self.buf) < size:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("connection closed while reading payload")
            self.buf += chunk
        payload, self.buf = self.buf[:size], self.buf[size:]
        return payload

    def send_data(self, seq, offset, payload):
        header = {"t": "data", "seq": seq, "offset": offset, "len": len(payload),
                  "crc32": format(zlib.crc32(payload) & 0xFFFFFFFF, "08x")}
        self.send_line(header)
        self.sock.sendall(payload)

    def send_chunk(self, seq, data, block, index, chunk_index):
        start = index * block
        end = min(start + block, len(data))
        pos = start + chunk_index * CHUNK
        piece = data[pos:min(pos + CHUNK, end)]
        self.send_data(seq, pos, piece)
        return seq + 1

    def send_block(self, seq, data, block, index):
        start = index * block
        end = min(start + block, len(data))
        pos = start
        while pos < end:
            piece = data[pos:min(pos + CHUNK, end)]
            seq += 1
            self.send_data(seq, pos, piece)
            pos += len(piece)
        return seq


def send_request(conn, op, path, size, digest, version=3, blocks="", block=0,
                 msize=0, msha="", par=0):
    request = {
        "t": "req", "v": version, "id": new_id(), "op": op, "path": path,
        "size": size, "sha256": digest, "offset": 0,
        "resume": True, "overwrite": True, "chunk": CHUNK,
    }
    if blocks:
        request.update({"blocks": blocks, "block": block, "msize": msize, "msha": msha})
    if par:
        request["par"] = par
    conn.send_line(request)
    return request["id"]


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p14-")
    store = os.path.join(base, "store")
    os.makedirs(store, exist_ok=True)
    servers = []

    try:
        # ---------- C1 参数校验 ----------
        checks = [
            (["--parallel-blocks", "0"], "parallel-blocks"),
            (["--parallel-blocks", "65"], "parallel-blocks"),
            (["--parallel-blocks", "abc"], "parallel-blocks"),
            (["--parallel-blocks", "2", "--proto", "2"], "parallel-blocks"),
        ]
        bad = []
        for args, keyword in checks:
            proc = run_client(args)
            if proc.returncode != 1 or keyword not in proc.stdout:
                bad.append("%s rc=%s" % (" ".join(args), proc.returncode))
        helped = run_client(["--help"])
        if "--parallel-blocks" not in helped.stdout:
            bad.append("--help 缺少 --parallel-blocks")
        record("C1 --parallel-blocks 参数校验", not bad, ";".join(bad))

        port = free_port()
        server = start_listener(port, store, ("--max-inbound", "4", "--max-outbound", "4"))
        servers.append(server)
        server_log = store.rstrip("\\/") + ".log"

        data = bytes((i * 37 + 11) & 0xFF for i in range(8 * BLOCK))
        digest = sha256(data)

        # ---------- C2 par 协商与上限钳制 ----------
        conn = Conn(port)
        send_request(conn, "send", "c2a.bin", len(data), digest, par=999)
        ready_a = conn.recv_line()
        conn.close()
        conn = Conn(port)
        send_request(conn, "send", "c2b.bin", len(data), digest)
        ready_b = conn.recv_line()
        conn.close()
        conn = Conn(port)
        send_request(conn, "send", "c2c.bin", len(data), digest, par=1)
        ready_c = conn.recv_line()
        conn.close()
        ok2 = (ready_a.get("t") == "ready" and ready_a.get("par") == 64
               and ready_b.get("t") == "ready" and "par" not in ready_b
               and ready_c.get("t") == "ready" and "par" not in ready_c)
        record("C2 par 协商：钳制到 64，未请求不回显", ok2,
               "a=%s b=%s c=%s" % (ready_a.get("par"), ready_b.get("par"), ready_c.get("par")))

        # ---------- C3 多段并行补空洞（push） ----------
        remote3 = "c3.bin"
        final3 = os.path.join(store, remote3)
        complete3 = {0, 2, 4, 6}
        write_part(final3 + ".part", data, BLOCK, complete3)
        write_meta(final3, len(data), digest, BLOCK, complete3)
        conn = Conn(port)
        sid = send_request(conn, "send", remote3, len(data), digest, par=3)
        ready3 = conn.recv_line()
        hint_ok = (ready3.get("t") == "ready" and ready3.get("par") == 3
                   and all(bit_of(ready3.get("blocks", ""), i) == (i in complete3)
                           for i in range(8)))
        seq = 0
        for chunk_index in range(BLOCK // CHUNK):
            for index in (1, 3, 5):
                seq = conn.send_chunk(seq, data, BLOCK, index, chunk_index)
        seq = conn.send_block(seq, data, BLOCK, 7)
        conn.send_line({"t": "done", "id": sid, "size": len(data), "sha256": digest,
                        "frames": seq})
        reply3 = conn.recv_line()
        conn.close()
        log3 = read_text(server_log)
        ok3 = (hint_ok and reply3.get("t") == "ok"
               and os.path.exists(final3) and sha256_file(final3) == digest
               and not os.path.exists(final3 + ".part")
               and "块级多段并行：3 段（接收）" in log3)
        record("C3 多段并行补空洞：跨块乱序接收并提交", ok3,
               "ready=%s reply=%s" % (hint_ok, reply3.get("t")))

        # ---------- C4 未协商 par 时乱序仍被拒绝 ----------
        conn = Conn(port)
        send_request(conn, "send", "c4.bin", len(data), digest)
        ready4 = conn.recv_line()
        seq = conn.send_block(0, data, BLOCK, 0)
        conn.send_data(seq + 1, 2 * BLOCK, data[2 * BLOCK:2 * BLOCK + CHUNK])
        reply4 = conn.recv_line()
        conn.close()
        ok4 = (ready4.get("t") == "ready" and "par" not in ready4
               and reply4.get("t") == "error" and reply4.get("code") == "frame_corrupt"
               and not os.path.exists(os.path.join(store, "c4.bin")))
        record("C4 未协商 par：跨块乱序仍返回 frame_corrupt", ok4,
               "code=%s" % reply4.get("code"))

        # ---------- C5 并行模式非法帧 ----------
        bad5 = []

        conn = Conn(port)
        sid = send_request(conn, "send", "c5a.bin", len(data), digest, par=3)
        conn.recv_line()
        # 只发头：服务端在读取负载前就会因跨块拒绝。
        conn.send_line({"t": "data", "seq": 1, "offset": 0, "len": BLOCK + CHUNK,
                        "crc32": "00000000"})
        reply = conn.recv_line()
        conn.close()
        if not (reply.get("t") == "error" and reply.get("code") == "bad_request"):
            bad5.append("跨块 code=%s" % reply.get("code"))

        remote5b = "c5b.bin"
        final5b = os.path.join(store, remote5b)
        complete5 = {0, 2, 4, 6}
        write_part(final5b + ".part", data, BLOCK, complete5)
        write_meta(final5b, len(data), digest, BLOCK, complete5)
        conn = Conn(port)
        send_request(conn, "send", remote5b, len(data), digest,
                     blocks=bitmap_hex(len(data), BLOCK, complete5), block=BLOCK,
                     msize=len(data), msha=digest, par=3)
        conn.recv_line()
        conn.send_line({"t": "data", "seq": 1, "offset": 0, "len": CHUNK,
                        "crc32": "00000000"})
        reply = conn.recv_line()
        conn.close()
        if not (reply.get("t") == "error" and reply.get("code") == "frame_corrupt"):
            bad5.append("重复块 code=%s" % reply.get("code"))

        conn = Conn(port)
        send_request(conn, "send", "c5c.bin", len(data), digest, par=3)
        conn.recv_line()
        conn.send_line({"t": "data", "seq": 1, "offset": CHUNK, "len": CHUNK,
                        "crc32": "00000000"})
        reply = conn.recv_line()
        conn.close()
        if not (reply.get("t") == "error" and reply.get("code") == "frame_corrupt"):
            bad5.append("块内跳跃 code=%s" % reply.get("code"))

        record("C5 并行模式非法帧被拒绝", not bad5, ";".join(bad5))

        # ---------- C6 中断后并行续传 ----------
        remote6 = "c6.bin"
        final6 = os.path.join(store, remote6)
        write_part(final6 + ".part", data, BLOCK, complete3)
        write_meta(final6, len(data), digest, BLOCK, complete3)
        conn = Conn(port)
        send_request(conn, "send", remote6, len(data), digest, par=2)
        conn.recv_line()
        seq = conn.send_block(0, data, BLOCK, 1)
        for chunk_index in range(8):
            seq = conn.send_chunk(seq, data, BLOCK, 3, chunk_index)
        conn.close()
        time.sleep(0.3)

        conn = Conn(port)
        sid = send_request(conn, "send", remote6, len(data), digest, par=2)
        ready6 = conn.recv_line()
        missing6 = [i for i in range(8) if not bit_of(ready6.get("blocks", ""), i)]
        seq = 0
        for index in missing6:
            seq = conn.send_block(seq, data, BLOCK, index)
        conn.send_line({"t": "done", "id": sid, "size": len(data), "sha256": digest,
                        "frames": seq})
        reply6 = conn.recv_line()
        conn.close()
        ok6 = (ready6.get("t") == "ready" and reply6.get("t") == "ok"
               and os.path.exists(final6) and sha256_file(final6) == digest)
        record("C6 并行中断后按位图续传完成", ok6,
               "missing=%s reply=%s" % (missing6, reply6.get("t")))

        # ---------- C7 服务端并行下发（pull） ----------
        store7 = os.path.join(base, "s7")
        data7 = bytes((i * 13 + 5) & 0xFF for i in range(6 * BLOCK))
        digest7 = sha256(data7)
        os.makedirs(store7, exist_ok=True)
        with open(os.path.join(store7, "c7.bin"), "wb") as handle:
            handle.write(data7)
        port7 = free_port()
        server7 = start_listener(port7, store7)
        servers.append(server7)

        have7 = {0, 2, 4}
        conn = Conn(port7)
        sid = send_request(conn, "pull", "c7.bin", 0, "", blocks=bitmap_hex(len(data7), BLOCK, have7),
                           block=BLOCK, msize=len(data7), msha=digest7, par=4)
        ready7 = conn.recv_line()
        received = 0
        orders = []
        seen_offsets = []
        while received < 3 * BLOCK:
            header = conn.recv_line()
            if header.get("t") != "data":
                break
            payload = conn.recv_exact(int(header.get("len", 0)))
            received += len(payload)
            seen_offsets.append(int(header.get("offset", -1)))
            orders.append(int(header.get("offset", -1)) // BLOCK)
        done7 = conn.recv_line()
        conn.send_line({"t": "ok", "id": sid})
        conn.close()
        log7 = read_text(store7.rstrip("\\/") + ".log")
        ok_offsets = all((off // BLOCK) in {1, 3, 5} for off in seen_offsets)
        ok_interleave = len(orders) >= 3 and len(set(orders[:3])) == 3
        ok7 = (ready7.get("t") == "ready" and ready7.get("par") == 4
               and received == 3 * BLOCK and ok_offsets and ok_interleave
               and done7.get("t") == "done"
               and "块级多段并行：4 段（下发）" in log7)
        record("C7 服务端并行下发：只发缺失块且跨块交织", ok7,
               "par=%s frames=%d first=%s done=%s log=%s"
               % (ready7.get("par"), len(orders), orders[:3], done7.get("t"),
                  "块级多段并行：4 段（下发）" in log7))

        # ---------- C8 端到端 CLI 并行收发 ----------
        big = os.path.join(base, "big.bin")
        with open(big, "wb") as handle:
            handle.write(data)
        client_store = os.path.join(base, "c8store")
        push8 = run_client(["--host", "127.0.0.1", "--port", str(port),
                            "--store-dir", client_store,
                            "--parallel-blocks", "4", "--send", big + "=c8.bin"])
        local8 = os.path.join(base, "c8local")
        pull8 = run_client(["--host", "127.0.0.1", "--port", str(port),
                            "--store-dir", local8,
                            "--parallel-blocks", "4", "--pull", "c8.bin=" + os.path.join(local8, "c8.bin")])
        got8 = os.path.join(store, "c8.bin")
        got8_local = os.path.join(local8, "c8.bin")
        ok8 = (push8.returncode == 0 and pull8.returncode == 0
               and os.path.exists(got8) and sha256_file(got8) == digest
               and os.path.exists(got8_local) and sha256_file(got8_local) == digest
               and "块级多段并行：4 段（发送）" in push8.stdout
               and "块级多段并行：4 段（接收）" in pull8.stdout)
        record("C8 CLI 并行发送/接收端到端一致", ok8,
               "rc=%s/%s push=%s pull=%s"
               % (push8.returncode, pull8.returncode,
                  push8.stdout.replace("\n", " | ")[-500:] or "",
                  pull8.stdout.replace("\n", " | ")[-500:] or ""))

        # ---------- C9 并行模式下完整性校验仍生效 ----------
        conn = Conn(port)
        sid = send_request(conn, "send", "c9.bin", len(data), digest, par=3)
        conn.recv_line()
        zeros = b"\x00" * BLOCK
        seq = 0
        for index in range(8):
            for chunk_index in range(BLOCK // CHUNK):
                seq += 1
                conn.send_data(seq, index * BLOCK + chunk_index * CHUNK, zeros[:CHUNK])
        conn.send_line({"t": "done", "id": sid, "size": len(data), "sha256": digest,
                        "frames": seq})
        reply9 = conn.recv_line()
        conn.close()
        ok9 = (reply9.get("t") == "error" and reply9.get("code") == "hash_mismatch"
               and not os.path.exists(os.path.join(store, "c9.bin")))
        record("C9 并行传输错误内容返回 hash_mismatch", ok9,
               "code=%s" % reply9.get("code"))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP14 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
