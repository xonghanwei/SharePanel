#!/usr/bin/env python3
"""P2 端到端验收：v2/v1 推拉、续传、并发上限、busy_file、优雅退出。

只依赖 Python 标准库。运行：python fileserver/tests/p2test.py
"""

import hashlib
import json
import os
import shutil
import signal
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
results = []


def record(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS " if ok else "FAIL ") + name + (("  -> " + detail) if detail else ""))


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def new_id():
    return "fs-" + uuid.uuid4().hex[:8]


class Conn:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=30)
        self.buf = b""

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def send_line(self, obj):
        self.sock.sendall(json.dumps(obj, separators=(",", ":")).encode("utf-8") + b"\n")

    def recv_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(max(65536, n - len(self.buf)))
            if not chunk:
                raise EOFError("connection closed while reading payload")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv_line(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("connection closed while reading control line")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8"))

    def send_data(self, seq, offset, payload, with_crc):
        header = {"t": "data", "seq": seq, "offset": offset, "len": len(payload)}
        if with_crc:
            header["crc32"] = format(zlib.crc32(payload) & 0xFFFFFFFF, "08x")
        self.send_line(header)
        self.sock.sendall(payload)


def push(port, remote, data, overwrite=True, version=2):
    sid = new_id()
    digest = sha256(data)
    conn = Conn(port)
    try:
        conn.send_line({
            "t": "req", "v": version, "id": sid, "op": "send", "path": remote,
            "size": len(data), "sha256": digest, "offset": 0,
            "resume": True, "overwrite": overwrite, "chunk": CHUNK,
        })
        msg = conn.recv_line()
        if msg.get("t") != "ready":
            return msg
        if msg.get("offset") != 0:
            return {"t": "error", "code": "bad_ready", "msg": "unexpected offset %s" % msg.get("offset")}

        seq = 0
        offset = 0
        while offset < len(data):
            piece = data[offset:offset + CHUNK]
            seq += 1
            conn.send_data(seq, offset, piece, with_crc=(version == 2))
            offset += len(piece)
        conn.send_line({"t": "done", "id": sid, "size": len(data), "sha256": digest, "frames": seq})
        return conn.recv_line()
    finally:
        conn.close()


def pull(port, remote, version=2):
    sid = new_id()
    conn = Conn(port)
    received = bytearray()
    try:
        conn.send_line({
            "t": "req", "v": version, "id": sid, "op": "pull", "path": remote,
            "size": 0, "sha256": "", "offset": 0,
            "resume": True, "overwrite": False, "chunk": CHUNK,
        })
        msg = conn.recv_line()
        if msg.get("t") != "ready":
            return msg, b""
        expected = msg.get("size", -1)
        while True:
            frame = conn.recv_line()
            kind = frame.get("t")
            if kind == "data":
                payload = conn.recv_exact(frame["len"])
                if frame.get("offset") != len(received):
                    return {"t": "error", "code": "bad_offset"}, bytes(received)
                received += payload
            elif kind == "done":
                if version == 2:
                    conn.send_line({
                        "t": "ok", "id": sid, "size": len(received),
                        "sha256": sha256(bytes(received)), "skipped": False, "verified": True,
                    })
                break
            elif kind == "ok":
                break
            elif kind == "error":
                return frame, bytes(received)
            else:
                return {"t": "error", "code": "bad_frame", "msg": str(kind)}, bytes(received)
        if expected != len(received):
            return {"t": "error", "code": "short", "msg": "%s != %s" % (expected, len(received))}, bytes(received)
        return msg, bytes(received)
    finally:
        conn.close()


def start_server(port, store, log_path):
    log_file = open(log_path, "wb")
    creation = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    proc = subprocess.Popen(
        [SERVER_EXE, "--listen-port", str(port), "--store-dir", store,
         "--timeout", "10", "--drain", "2", "--verbose"],
        stdout=log_file, stderr=subprocess.STDOUT, creationflags=creation)
    return proc, log_file


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_file(path, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path) and os.path.getsize(path) > 0:
            return True
        time.sleep(0.1)
    return False


def main():
    if not os.path.exists(SERVER_EXE):
        print("FileServer.exe 不存在：" + SERVER_EXE)
        return 2

    store = os.path.join(tempfile.gettempdir(), "fileserver-p2test")
    shutil.rmtree(store, ignore_errors=True)
    os.makedirs(store, exist_ok=True)

    port = free_port()
    log_path = os.path.join(tempfile.gettempdir(), "fileserver-p2test.log")
    proc, log_file = start_server(port, store, log_path)
    time.sleep(1.0)
    if proc.poll() is not None:
        print("服务端启动失败，日志：" + log_path)
        print(open(log_path, "rb").read().decode("utf-8", "replace"))
        return 2

    try:
        # 1. v2 推送
        data = os.urandom(3 * 1024 * 1024)
        msg = push(port, "v2/push.bin", data, overwrite=True, version=2)
        ok = msg.get("t") == "ok" and not msg.get("skipped", True)
        target = os.path.join(store, "v2", "push.bin")
        ok = ok and os.path.exists(target) and sha256(open(target, "rb").read()) == sha256(data)
        record("v2 push 3MiB", ok, str(msg))

        # 2. v2 拉取
        msg, got = pull(port, "v2/push.bin", version=2)
        record("v2 pull 3MiB", msg.get("t") == "ready" and got == data, str(msg.get("t")))

        # 2.1 空文件 push/pull
        msg = push(port, "v2/empty.bin", b"", overwrite=True, version=2)
        empty_path = os.path.join(store, "v2", "empty.bin")
        ok = msg.get("t") == "ok" and os.path.exists(empty_path) and os.path.getsize(empty_path) == 0
        msg2, got = pull(port, "v2/empty.bin", version=2)
        ok = ok and msg2.get("t") == "ready" and got == b""
        record("空文件 push/pull", ok, "%s / %s" % (msg.get("t"), msg2.get("t")))

        # 3. v1 推送（无 crc32）
        v1data = os.urandom(1024 * 1024)
        msg = push(port, "v1/push.bin", v1data, overwrite=True, version=1)
        target = os.path.join(store, "v1", "push.bin")
        ok = msg.get("t") == "ok" and os.path.exists(target) and open(target, "rb").read() == v1data
        record("v1 push 1MiB", ok, str(msg))

        # 4. v1 拉取（服务端发完 data 直接 ok）
        msg, got = pull(port, "v1/push.bin", version=1)
        record("v1 pull 1MiB", msg.get("t") == "ready" and got == v1data, str(msg.get("t")))

        # 5. 同名幂等跳过
        msg = push(port, "v2/push.bin", data, overwrite=False, version=2)
        record("push 同名哈希一致 -> skipped", msg.get("t") == "ok" and msg.get("skipped") is True, str(msg))

        # 6. 同名不同内容且不覆盖 -> exists
        msg = push(port, "v2/push.bin", b"different" * 1000, overwrite=False, version=2)
        record("push 同名不同内容 -> exists", msg.get("t") == "error" and msg.get("code") == "exists", str(msg))

        # 7. 续传：先传 17MiB 后断开，再从 meta 续传
        big = os.urandom(20 * 1024 * 1024)
        sid = new_id()
        digest = sha256(big)
        conn = Conn(port)
        conn.send_line({
            "t": "req", "v": 2, "id": sid, "op": "send", "path": "v2/resume.bin",
            "size": len(big), "sha256": digest, "offset": 0,
            "resume": True, "overwrite": True, "chunk": CHUNK,
        })
        ready = conn.recv_line()
        sent = 0
        seq = 0
        while sent < 17 * 1024 * 1024:
            piece = big[sent:sent + CHUNK]
            seq += 1
            conn.send_data(seq, sent, piece, with_crc=True)
            sent += len(piece)
        conn.close()
        time.sleep(0.8)

        conn = Conn(port)
        sid2 = new_id()
        conn.send_line({
            "t": "req", "v": 2, "id": sid2, "op": "send", "path": "v2/resume.bin",
            "size": len(big), "sha256": digest, "offset": 0,
            "resume": True, "overwrite": True, "chunk": CHUNK,
        })
        ready2 = conn.recv_line()
        resume_offset = ready2.get("offset", -1)
        seq = 0
        offset = resume_offset
        while offset < len(big):
            piece = big[offset:offset + CHUNK]
            seq += 1
            conn.send_data(seq, offset, piece, with_crc=True)
            offset += len(piece)
        conn.send_line({"t": "done", "id": sid2, "size": len(big), "sha256": digest, "frames": seq})
        final = conn.recv_line()
        conn.close()
        target = os.path.join(store, "v2", "resume.bin")
        ok = (ready2.get("t") == "ready" and resume_offset >= 16 * 1024 * 1024
              and final.get("t") == "ok" and os.path.exists(target)
              and sha256(open(target, "rb").read()) == digest)
        record("断点续传 offset=%d" % resume_offset, ok, str(final))

        # 8. 并发 16 会话（8 推 + 8 拉）
        shared = os.urandom(1024 * 1024)
        push(port, "shared.bin", shared, overwrite=True, version=2)
        errors = []

        def worker(i, mode):
            try:
                if mode == "push":
                    payload = os.urandom(512 * 1024)
                    m = push(port, "conc/push-%d.bin" % i, payload, overwrite=True, version=2)
                    if m.get("t") != "ok":
                        errors.append("push-%d: %s" % (i, m))
                    else:
                        path = os.path.join(store, "conc", "push-%d.bin" % i)
                        if open(path, "rb").read() != payload:
                            errors.append("push-%d content mismatch" % i)
                else:
                    m, got = pull(port, "shared.bin", version=2)
                    if m.get("t") != "ready" or got != shared:
                        errors.append("pull-%d: %s" % (i, m.get("t")))
            except Exception as exc:  # noqa: BLE001
                errors.append("%s-%d: %s" % (mode, i, exc))

        threads = []
        for i in range(8):
            threads.append(threading.Thread(target=worker, args=(i, "push")))
            threads.append(threading.Thread(target=worker, args=(i, "pull")))
        for t in threads:
            t.start()
        for t in threads:
            t.join(60)
        record("并发 16 会话（8 推 8 拉）", not errors, "; ".join(errors[:3]))

        # 9. 控满 16 个会话后第 17 个连接收到 busy
        holders = []
        held = 0
        for i in range(16):
            try:
                c = Conn(port)
                c.send_line({
                    "t": "req", "v": 2, "id": new_id(), "op": "send",
                    "path": "hold/h-%d.bin" % i, "size": 10,
                    "sha256": sha256(b"0123456789"), "offset": 0,
                    "resume": True, "overwrite": True, "chunk": CHUNK,
                })
                m = c.recv_line()
                if m.get("t") == "ready":
                    holders.append(c)
                    held += 1
                else:
                    c.close()
            except Exception:  # noqa: BLE001
                pass
        busy_code = None
        try:
            extra = Conn(port)
            m = extra.recv_line()
            busy_code = m.get("code") if m.get("t") == "error" else m.get("t")
            extra.close()
        except Exception as exc:  # noqa: BLE001
            busy_code = "exception: %s" % exc
        for c in holders:
            c.close()
        record("第 17 个入站连接 -> busy", held == 16 and busy_code == "busy",
               "held=%d code=%s" % (held, busy_code))
        time.sleep(0.8)

        # 10. 同一目标并发写 -> busy_file
        conn_a = Conn(port)
        conn_a.send_line({
            "t": "req", "v": 2, "id": new_id(), "op": "send", "path": "same.bin",
            "size": 100, "sha256": sha256(b"a" * 100), "offset": 0,
            "resume": True, "overwrite": True, "chunk": CHUNK,
        })
        ready_a = conn_a.recv_line()
        msg_b = push(port, "same.bin", b"b" * 100, overwrite=True, version=2)
        conn_a.close()
        record("同一目标并发写 -> busy_file",
               ready_a.get("t") == "ready" and msg_b.get("t") == "error"
               and msg_b.get("code") == "busy_file", str(msg_b))
        time.sleep(0.5)

        # 11. 优雅退出
        if os.name == "nt":
            os.kill(proc.pid, signal.CTRL_BREAK_EVENT)
        else:
            proc.send_signal(signal.SIGINT)
        try:
            code = proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            code = proc.wait()
        log_file.close()
        text = open(log_path, "rb").read().decode("utf-8", "replace")
        has_summary = "[SUMMARY]" in text
        has_file_done = "[FILE_DONE]" in text
        record("优雅退出 + [SUMMARY]", code == 0 and has_summary and has_file_done,
               "exit=%s summary=%s file_done=%s" % (code, has_summary, has_file_done))
    finally:
        if proc.poll() is None:
            proc.kill()
        log_file.close()

    failed = [r for r in results if not r[1]]
    print("\n%d/%d 通过" % (len(results) - len(failed), len(results)))
    if failed:
        print("日志：%s" % log_path)
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
