#!/usr/bin/env python3
"""P4 并发与可靠性验收：故障注入（F1/F3/F4/F7）与 C3/C4/C6。

只依赖 Python 标准库。运行：python fileserver/tests/p4test.py
服务端日志一律落文件，避免未读取管道阻塞工作线程。
"""

import hashlib
import json
import os
import re
import shutil
import signal
import socket
import struct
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
MIB = 1024 * 1024
SUMMARY_RE = re.compile(
    r"\[SUMMARY\] tasks=(\d+) ok=(\d+) failed=(\d+) skipped=(\d+) bytes=(\d+) "
    r"elapsed=([\d.]+)s exit=(\d+)"
)
OFFSET_RE = re.compile(r"续传决策：offset=(\d+)")

results = []
LOG_FILES = []


def record(name, ok, detail=""):
    results.append((name, bool(ok), detail))
    print(("PASS " if ok else "FAIL ") + name + (("  -> " + detail) if detail else ""))


def skip(name, reason):
    print("SKIP " + name + "  -> " + reason)


def open_log(path):
    handle = open(path, "w", encoding="utf-8", errors="replace")
    LOG_FILES.append(handle)
    return handle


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
    if proc is None or proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def start_listener(port, store, log_path, extra=(), group=True):
    os.makedirs(store, exist_ok=True)
    # Windows 下必须使用独立进程组，否则 CTRL_BREAK 会广播到测试进程自身。
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" and group else 0
    proc = subprocess.Popen(
        [SERVER_EXE, "--listen-port", str(port), "--listen-address", "127.0.0.1",
         "--store-dir", store, *extra],
        stdout=open_log(log_path), stderr=subprocess.STDOUT, text=True,
        creationflags=flags)
    # 用启动日志判断就绪，避免探测连接产生一次额外的失败会话。
    if not wait_log(log_path, "启动：监听", 20.0):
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


def read_text(path):
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        return handle.read()


def wait_log(path, needle, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if needle in read_text(path):
                return True
        except OSError:
            pass
        time.sleep(0.1)
    return False


def write_file(path, data):
    with open(path, "wb") as handle:
        handle.write(data)


def write_meta(final_path, size, sha, verified, chunk=CHUNK):
    meta = {
        "v": 2, "size": size, "sha256": sha, "chunk": chunk,
        "verified": verified,
        "updated": time.strftime("%Y-%m-%dT%H:%M:%S.000"),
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

    def abort(self):
        """模拟进程被强杀：RST 关闭，避免对端读到正常 FIN 语义。"""
        try:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                 struct.pack("ii", 1, 0))
        except OSError:
            pass
        self.close()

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


def begin_push(port, remote, data, overwrite=True):
    conn = Conn(port)
    conn.send_line({
        "t": "req", "v": 2, "id": new_id(), "op": "send", "path": remote,
        "size": len(data), "sha256": sha256(data), "offset": 0,
        "resume": True, "overwrite": overwrite, "chunk": CHUNK,
    })
    return conn, conn.recv_line()


def send_range(conn, data, start, end, delay=0.0):
    seq = 0
    offset = start
    while offset < end:
        piece = data[offset:min(offset + CHUNK, end)]
        seq += 1
        conn.send_data(seq, offset, piece)
        offset += len(piece)
        if delay:
            time.sleep(delay)
    return seq


def push(port, remote, data, overwrite=True):
    conn, ready = begin_push(port, remote, data, overwrite)
    try:
        if ready.get("t") != "ready":
            return ready
        seq = send_range(conn, data, 0, len(data))
        conn.send_line({"t": "done", "id": new_id(), "size": len(data),
                        "sha256": sha256(data), "frames": seq})
        return conn.recv_line()
    finally:
        conn.close()


# ---------------------------------------------------------------- F1
def case_f1(base):
    store = os.path.join(base, "f1")
    port = free_port()
    log_path = os.path.join(base, "f1.log")
    server = start_listener(port, store, log_path)
    client_dir = os.path.join(base, "f1-client")
    os.makedirs(client_dir, exist_ok=True)
    try:
        data = os.urandom(24 * MIB)
        digest = sha256(data)
        src = os.path.join(client_dir, "big.bin")
        write_file(src, data)

        conn, ready = begin_push(port, "big.bin", data, overwrite=True)
        try:
            if ready.get("t") != "ready":
                raise RuntimeError("未收到 ready：%s" % ready)
            # 送达 19 MiB 后模拟 taskkill：RST 断开，不给 done。
            send_range(conn, data, 0, 19 * MIB)
        finally:
            conn.abort()
        time.sleep(1.5)

        part = os.path.join(store, "big.bin.part")
        meta_path = os.path.join(store, "big.bin.part.meta")
        kept = os.path.exists(part) and os.path.getsize(part) > 0 and os.path.exists(meta_path)
        verified = read_meta(os.path.join(store, "big.bin"))["verified"] if kept else -1

        proc = run_client(["--host", "127.0.0.1", "--port", str(port),
                           "--store-dir", client_dir, "--send", src + "=big.bin"])
        match = OFFSET_RE.search(proc.stdout)
        offset = int(match.group(1)) if match else -1
        target = os.path.join(store, "big.bin")
        ok = (kept and verified >= 16 * MIB and offset == verified
              and proc.returncode == 0 and os.path.exists(target)
              and sha256_file(target) == digest
              and not os.path.exists(part) and not os.path.exists(meta_path))
        record("F1 强杀对端后保留 .part/meta 并从 verified 续传", ok,
               "kept=%s verified=%s resume=%s rc=%s" % (kept, verified, offset, proc.returncode))
    finally:
        stop_process(server)


# ---------------------------------------------------------------- F3
def case_f3(base):
    store = os.path.join(base, "f3")
    port = free_port()
    log_path = os.path.join(base, "f3.log")
    server = start_listener(port, store, log_path)
    client_dir = os.path.join(base, "f3-client")
    os.makedirs(client_dir, exist_ok=True)
    try:
        data = os.urandom(2 * MIB)
        digest = sha256(data)
        src = os.path.join(client_dir, "corrupt.bin")
        write_file(src, data)
        target = os.path.join(store, "corrupt.bin")

        prefix = bytearray(data[:MIB])
        prefix[100] ^= 0xFF  # 篡改已验证前缀
        write_file(target + ".part", bytes(prefix))
        write_meta(target, len(data), digest, MIB)

        proc = run_client(["--host", "127.0.0.1", "--port", str(port),
                           "--store-dir", client_dir, "--retries", "0",
                           "--send", src + "=corrupt.bin"])
        part = target + ".part"
        reset = (os.path.exists(part) and os.path.getsize(part) == 0
                 and read_meta(target)["verified"] == 0)
        first_ok = proc.returncode == 5 and "hash_mismatch" in proc.stdout and reset

        proc2 = run_client(["--host", "127.0.0.1", "--port", str(port),
                            "--store-dir", client_dir, "--retries", "2",
                            "--send", src + "=corrupt.bin"])
        ok = (first_ok and proc2.returncode == 0 and os.path.exists(target)
              and sha256_file(target) == digest)
        record("F3 .part 前缀被篡改 -> hash_mismatch、重置为 0、重传成功", ok,
               "rc1=%s reset=%s rc2=%s" % (proc.returncode, reset, proc2.returncode))
    finally:
        stop_process(server)


# ---------------------------------------------------------------- F4
def case_f4(base):
    store = os.path.join(base, "f4")
    port = free_port()
    log_path = os.path.join(base, "f4.log")
    server = start_listener(port, store, log_path)
    client_dir = os.path.join(base, "f4-client")
    os.makedirs(client_dir, exist_ok=True)
    try:
        data = os.urandom(2 * MIB)
        digest = sha256(data)
        src = os.path.join(client_dir, "meta.bin")
        write_file(src, data)
        target = os.path.join(store, "meta.bin")

        write_file(target + ".part", data[:MIB])
        write_meta(target, len(data), "0" * 64, MIB)  # 篡改 meta.sha256

        proc = run_client(["--host", "127.0.0.1", "--port", str(port),
                           "--store-dir", client_dir, "--retries", "0",
                           "--send", src + "=meta.bin"])
        rejected = wait_log(log_path, "续传元数据与请求不匹配", 5.0)
        ok = (proc.returncode == 0 and rejected and os.path.exists(target)
              and sha256_file(target) == digest
              and not os.path.exists(target + ".part")
              and not os.path.exists(target + ".part.meta"))
        record("F4 篡改 .part.meta 的 sha256 -> 拒绝续传、从头开始", ok,
               "rc=%s rejected=%s" % (proc.returncode, rejected))
    finally:
        stop_process(server)


# ---------------------------------------------------------------- F7
def case_f7(base):
    store = os.path.join(base, "f7")
    port = free_port()
    log_path = os.path.join(base, "f7.log")
    server = start_listener(port, store, log_path, ["--drain", "3", "--timeout", "10"],
                            group=True)
    client_dir = os.path.join(base, "f7-client")
    os.makedirs(client_dir, exist_ok=True)
    try:
        data = os.urandom(16 * MIB)
        digest = sha256(data)
        src = os.path.join(client_dir, "drain.bin")
        write_file(src, data)

        conn, ready = begin_push(port, "drain.bin", data, overwrite=True)
        if ready.get("t") != "ready":
            raise RuntimeError("未收到 ready：%s" % ready)
        sender = threading.Thread(target=lambda: _send_until_closed(conn, data), daemon=True)
        sender.start()
        time.sleep(4.2)

        if os.name == "nt":
            server.send_signal(signal.CTRL_BREAK_EVENT)
        else:
            server.send_signal(signal.SIGINT)
        try:
            code = server.wait(timeout=15)
        except subprocess.TimeoutExpired:
            server.kill()
            code = server.wait()
        conn.close()

        part = os.path.join(store, "drain.bin.part")
        meta_path = os.path.join(store, "drain.bin.part.meta")
        kept = os.path.exists(part) and os.path.getsize(part) > 0 and os.path.exists(meta_path)
        text = read_text(log_path)
        graceful = "[SUMMARY]" in text and code == 0

        server2 = start_listener(port, store, os.path.join(base, "f7-restart.log"))
        try:
            proc = run_client(["--host", "127.0.0.1", "--port", str(port),
                               "--store-dir", client_dir, "--send", src + "=drain.bin"])
            match = OFFSET_RE.search(proc.stdout)
            offset = int(match.group(1)) if match else -1
            target = os.path.join(store, "drain.bin")
            ok = (kept and graceful and offset > 0 and proc.returncode == 0
                  and os.path.exists(target) and sha256_file(target) == digest)
            record("F7 Ctrl+C 优雅退出保留 .part，重启后续传成功", ok,
                   "kept=%s exit=%s resume=%s rc=%s" % (kept, code, offset, proc.returncode))
        finally:
            stop_process(server2)
    finally:
        stop_process(server)


def _send_until_closed(conn, data):
    try:
        send_range(conn, data, 0, len(data), delay=0.02)
    except OSError:
        pass


# ---------------------------------------------------------------- C4
def case_c4(base):
    store = os.path.join(base, "c4")
    port = free_port()
    log_path = os.path.join(base, "c4.log")
    server = start_listener(port, store, log_path)
    client_dir = os.path.join(base, "c4-client")
    os.makedirs(client_dir, exist_ok=True)
    try:
        data = os.urandom(4 * MIB)
        digest = sha256(data)
        src = os.path.join(client_dir, "same.bin")
        write_file(src, data)

        conn, ready = begin_push(port, "same.bin", data, overwrite=True)
        if ready.get("t") != "ready":
            raise RuntimeError("未收到 ready：%s" % ready)

        result = {}

        def slow_push():
            try:
                seq = send_range(conn, data, 0, len(data), delay=0.04)
                conn.send_line({"t": "done", "id": new_id(), "size": len(data),
                                "sha256": digest, "frames": seq})
                result["first"] = conn.recv_line()
            except (OSError, EOFError) as exc:  # noqa: BLE001
                result["first_error"] = str(exc)
            finally:
                conn.close()

        thread = threading.Thread(target=slow_push)
        thread.start()
        time.sleep(0.4)

        proc = run_client(["--host", "127.0.0.1", "--port", str(port),
                           "--store-dir", client_dir, "--retries", "4",
                           "--send", src + "=same.bin"])
        thread.join(30)

        summary = summary_of(proc.stdout)
        busy_logged = wait_log(log_path, "busy_file", 5.0)
        target = os.path.join(store, "same.bin")
        ok = (busy_logged and proc.returncode == 0 and summary is not None
              and summary["skipped"] == "1"
              and os.path.exists(target) and sha256_file(target) == digest)
        record("C4 同目标并发 -> busy_file、重试后恢复", ok,
               "busy=%s rc=%s summary=%s" % (busy_logged, proc.returncode, summary))
    finally:
        stop_process(server)


# ---------------------------------------------------------------- C6
def case_c6(base):
    store = os.path.join(base, "c6")
    port = free_port()
    log_path = os.path.join(base, "c6.log")
    server = start_listener(port, store, log_path, ["--max-inbound", "16"])
    client_dir = os.path.join(base, "c6-client")
    os.makedirs(client_dir, exist_ok=True)
    try:
        def short_lived():
            try:
                sock = socket.create_connection(("127.0.0.1", port), timeout=5)
                sock.close()
            except OSError:
                pass

        for _ in range(10):
            threads = [threading.Thread(target=short_lived) for _ in range(10)]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join(10)
            time.sleep(0.05)
        time.sleep(1.0)

        alive = server.poll() is None

        # 若计数未归还，16 个占位会话会拿不到 ready。
        holders = []
        for index in range(16):
            holder = Conn(port)
            holder.send_line({
                "t": "req", "v": 2, "id": new_id(), "op": "send",
                "path": "hold-%d.bin" % index,
                "size": 10, "sha256": sha256(b"0123456789"), "offset": 0,
                "resume": True, "overwrite": True, "chunk": CHUNK,
            })
            if holder.recv_line().get("t") == "ready":
                holders.append(holder)
            else:
                holder.close()
        slots_free = len(holders) == 16
        for holder in holders:
            holder.close()
        time.sleep(1.0)

        payload = os.urandom(256 * 1024)
        src = os.path.join(client_dir, "after-burst.bin")
        write_file(src, payload)
        proc = run_client(["--host", "127.0.0.1", "--port", str(port),
                           "--store-dir", client_dir, "--send", src + "=after-burst.bin"])
        target = os.path.join(store, "after-burst.bin")
        ok = (alive and slots_free and proc.returncode == 0
              and os.path.exists(target) and sha256_file(target) == sha256(payload))
        record("C6 100 次短连接后计数归还、服务可用", ok,
               "alive=%s slots=%d rc=%s" % (alive, len(holders), proc.returncode))
    finally:
        stop_process(server)


# ---------------------------------------------------------------- C3
def case_c3(base):
    source_store = os.path.join(base, "c3-source")
    target_store = os.path.join(base, "c3-target")
    source_port = free_port()
    port = free_port()
    source_log = os.path.join(base, "c3-source.log")
    log_path = os.path.join(base, "c3-target.log")
    source = start_listener(source_port, source_store, source_log)
    client_dir = os.path.join(base, "c3-client")
    os.makedirs(client_dir, exist_ok=True)

    server = None
    try:
        pulls = []
        expected = {}
        for index in range(4):
            payload = os.urandom(4 * MIB + index)
            name = "src-%d.bin" % index
            write_file(os.path.join(source_store, name), payload)
            expected[name] = sha256(payload)
            pulls.extend(["--pull", name + "=" + os.path.join(target_store, name)])

        server = start_listener(port, target_store, log_path,
                                ["--host", "127.0.0.1", "--port", str(source_port),
                                 "--max-inbound", "16", "--max-outbound", "4", *pulls])

        errors = []
        pushed = {}

        def push_worker(index):
            try:
                payload = os.urandom(2 * MIB + index)
                name = "push-%d.bin" % index
                src = os.path.join(client_dir, name)
                write_file(src, payload)
                proc = run_client(["--host", "127.0.0.1", "--port", str(port),
                                   "--store-dir", client_dir, "--send", src + "=" + name])
                if proc.returncode != 0:
                    errors.append("%s rc=%s" % (name, proc.returncode))
                pushed[name] = sha256(payload)
            except Exception as exc:  # noqa: BLE001
                errors.append(str(exc))

        threads = [threading.Thread(target=push_worker, args=(i,)) for i in range(8)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join(120)

        deadline = time.time() + 60
        complete = False
        while time.time() < deadline:
            complete = all(
                os.path.exists(os.path.join(target_store, name))
                and sha256_file(os.path.join(target_store, name)) == digest
                for name, digest in {**expected, **pushed}.items())
            if complete:
                break
            time.sleep(0.2)

        if os.name == "nt":
            server.send_signal(signal.CTRL_BREAK_EVENT)
        else:
            server.send_signal(signal.SIGINT)
        try:
            code = server.wait(timeout=20)
        except subprocess.TimeoutExpired:
            server.kill()
            code = server.wait()
        summary = summary_of(read_text(log_path))
        ok = (not errors and complete and code == 0 and summary is not None
              and summary["tasks"] == "4" and summary["ok"] == "12"
              and summary["failed"] == "0" and summary["exit"] == "0")
        record("C3 监听收 8 个 push 同时对外 pull 4 个", ok,
               "complete=%s rc=%s summary=%s" % (complete, code, summary))
    finally:
        stop_process(server)
        stop_process(source)


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p4-")
    try:
        for case in (case_f1, case_f3, case_f4, case_f7, case_c4, case_c6, case_c3):
            try:
                case(base)
            except Exception as exc:  # noqa: BLE001
                record(case.__name__, False, "异常：%s" % exc)
    finally:
        for handle in LOG_FILES:
            handle.close()
        shutil.rmtree(base, ignore_errors=True)

    skip("F2 拔网线 30 秒", "需要物理断网/虚拟网卡，自动化环境不可注入")
    skip("F5 磁盘写满", "需要可限制容量的卷，自动化环境不可注入")
    skip("F6 校验期间限速", "需要可阻塞哈希 I/O 的注入点，已由 beat 代码路径覆盖")

    failed = [name for name, ok, _ in results if not ok]
    print("\n%d/%d 通过" % (len(results) - len(failed), len(results)))
    if failed:
        print("失败：" + ", ".join(failed))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
