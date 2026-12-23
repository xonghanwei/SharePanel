#!/usr/bin/env python3
"""P9 端到端验收：传输限速（--limit-rate）与配额（--quota）。

覆盖：参数校验、服务端限速实际生效（实测吞吐）、不限速回归、配额超限拒收、
      配额内通过 + 运行时占用记账、启动扫描占用、鉴权 + 限速 + 配额叠加、
      客户端侧限速（pull 方向）。

只依赖 Python 标准库。运行：python fileserver/tests/p9test.py
"""

import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SERVER_EXE = os.path.join(ROOT, "bin", "FileServer.exe")

KEY = "correct-horse-battery-staple"
MIB = 1024 * 1024
RATE = 1024 * 1024          # 1 MiB/s
BIG_SIZE = 6 * MIB          # 受限传输足够长，足以抵消 socket 缓冲
BIG_MIN_ELAPSED = 2.5       # 6 MiB @ 1 MiB/s：突发 1 MiB 后仍需约 5 s
FREE_MAX_ELAPSED = 2.0      # 不限速时本机回环应远低于该阈值

results = []

SUMMARY_RE = re.compile(
    r"\[SUMMARY\] tasks=(\d+) ok=(\d+) failed=(\d+) skipped=(\d+) bytes=(\d+) "
    r"elapsed=([\d.]+)s exit=(\d+)"
)


def record(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS " if ok else "FAIL ") + name + (("  -> " + detail) if detail else ""))


def pattern(size, seed=0):
    """快速生成确定性的测试数据（不做大文件逐字节循环）。"""
    unit = bytes((i * 37 + seed) & 0xFF for i in range(256))
    return (unit * (size // len(unit) + 1))[:size]


def sha256_file(path):
    import hashlib
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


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


def log_path_for(store):
    return store.rstrip("\\/") + ".log"


def start_listener(port, store, extra=()):
    log = open(log_path_for(store), "w", encoding="utf-8", errors="replace")
    proc = subprocess.Popen(
        [SERVER_EXE, "--listen-port", str(port), "--listen-address", "127.0.0.1",
         "--store-dir", store, *extra],
        stdout=log, stderr=subprocess.STDOUT, text=True)
    if not wait_port(port, 15.0):
        stop_process(proc)
        raise RuntimeError("监听端口未就绪：%d" % port)
    return proc


def read_log(store):
    try:
        with open(log_path_for(store), "r", encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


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


def write_file(path, data):
    with open(path, "wb") as handle:
        handle.write(data)
    return path


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p9-")
    servers = []

    try:
        # ---------- C1 参数校验 ----------
        proc = run_client(["--listen-port", "0", "--limit-rate=abc"])
        bad_rate = proc.returncode == 1 and "limit-rate" in proc.stdout
        proc = run_client(["--listen-port", "0", "--quota=-5"])
        bad_quota = proc.returncode == 1 and "quota" in proc.stdout
        record("C1 --limit-rate/--quota 非法取值被拒", bad_rate and bad_quota,
               "rate=%s quota=%s" % (bad_rate, bad_quota))

        # 公共测试数据
        big = pattern(BIG_SIZE)
        big_src = write_file(os.path.join(base, "big.bin"), big)
        big_sha = sha256_file(big_src)

        # ---------- C2 服务端限速生效（push 方向） ----------
        store2 = os.path.join(base, "s2")
        os.makedirs(store2, exist_ok=True)
        port2 = free_port()
        server2 = start_listener(port2, store2, ("--limit-rate", str(RATE)))
        servers.append(server2)
        started = time.monotonic()
        proc = run_client(["--host", "127.0.0.1", "--port", str(port2),
                           "--store-dir", os.path.join(base, "client2"),
                           "--send", big_src + "=big.bin"])
        elapsed2 = time.monotonic() - started
        target2 = os.path.join(store2, "big.bin")
        ok = (proc.returncode == 0 and os.path.exists(target2)
              and sha256_file(target2) == big_sha
              and elapsed2 >= BIG_MIN_ELAPSED
              and "传输限速已启用" in read_log(store2))
        record("C2 服务端 --limit-rate 生效（push）", ok,
               "rc=%s elapsed=%.2fs" % (proc.returncode, elapsed2))

        # ---------- C3 不限速回归 ----------
        store3 = os.path.join(base, "s3")
        os.makedirs(store3, exist_ok=True)
        port3 = free_port()
        server3 = start_listener(port3, store3, ("--limit-rate", "0"))
        servers.append(server3)
        started = time.monotonic()
        proc = run_client(["--host", "127.0.0.1", "--port", str(port3),
                           "--store-dir", os.path.join(base, "client3"),
                           "--send", big_src + "=big.bin"])
        elapsed3 = time.monotonic() - started
        target3 = os.path.join(store3, "big.bin")
        ok = (proc.returncode == 0 and os.path.exists(target3)
              and sha256_file(target3) == big_sha
              and elapsed3 < FREE_MAX_ELAPSED
              and "传输限速已启用" not in read_log(store3))
        record("C3 --limit-rate 0 不限速回归", ok,
               "rc=%s elapsed=%.2fs" % (proc.returncode, elapsed3))

        # ---------- C4 配额超限拒收 ----------
        store4 = os.path.join(base, "s4")
        os.makedirs(store4, exist_ok=True)
        port4 = free_port()
        server4 = start_listener(port4, store4, ("--quota", str(MIB)))
        servers.append(server4)
        src4 = write_file(os.path.join(base, "c4.bin"), pattern(2 * MIB, 5))
        proc = run_client(["--host", "127.0.0.1", "--port", str(port4),
                           "--store-dir", os.path.join(base, "client4"),
                           "--send", src4 + "=c4.bin"])
        log4 = read_log(store4)
        ok = (proc.returncode == 9 and "quota_exceeded" in proc.stdout
              and not os.path.exists(os.path.join(store4, "c4.bin"))
              and "配额已启用" in log4 and "quota_exceeded" in log4)
        record("C4 超配额推送被拒", ok,
               "rc=%s code=%s" % (proc.returncode, "quota_exceeded" in proc.stdout))

        # ---------- C5 配额内通过 + 运行时占用记账 ----------
        store5 = os.path.join(base, "s5")
        os.makedirs(store5, exist_ok=True)
        port5 = free_port()
        server5 = start_listener(port5, store5, ("--quota", str(MIB)))
        servers.append(server5)
        host5 = ["--host", "127.0.0.1", "--port", str(port5),
                 "--store-dir", os.path.join(base, "client5")]
        half = 512 * 1024
        src_a = write_file(os.path.join(base, "c5a.bin"), pattern(half, 1))
        src_b = write_file(os.path.join(base, "c5b.bin"), pattern(half, 2))
        src_c = write_file(os.path.join(base, "c5c.bin"), pattern(1024, 3))
        proc_a = run_client([*host5, "--send", src_a + "=c5a.bin"])
        proc_b = run_client([*host5, "--send", src_b + "=c5b.bin"])
        proc_c = run_client([*host5, "--send", src_c + "=c5c.bin"])
        ok = (proc_a.returncode == 0 and proc_b.returncode == 0
              and proc_c.returncode == 9 and "quota_exceeded" in proc_c.stdout
              and os.path.exists(os.path.join(store5, "c5a.bin"))
              and os.path.exists(os.path.join(store5, "c5b.bin"))
              and not os.path.exists(os.path.join(store5, "c5c.bin")))
        record("C5 配额内通过、写满后拒收", ok,
               "a=%s b=%s c=%s" % (proc_a.returncode, proc_b.returncode, proc_c.returncode))

        # ---------- C6 启动扫描占用（重启后仍按已用空间判定） ----------
        store6 = os.path.join(base, "s6")
        os.makedirs(store6, exist_ok=True)
        write_file(os.path.join(store6, "existing.bin"), pattern(800 * 1024, 4))
        port6 = free_port()
        server6 = start_listener(port6, store6, ("--quota", str(MIB)))
        servers.append(server6)
        src6 = write_file(os.path.join(base, "c6.bin"), pattern(512 * 1024, 6))
        proc = run_client(["--host", "127.0.0.1", "--port", str(port6),
                           "--store-dir", os.path.join(base, "client6"),
                           "--send", src6 + "=c6.bin"])
        ok = (proc.returncode == 9 and "quota_exceeded" in proc.stdout
              and not os.path.exists(os.path.join(store6, "c6.bin"))
              and "配额已启用" in read_log(store6))
        record("C6 启动扫描占用计入配额", ok, "rc=%s" % proc.returncode)

        # ---------- C7 鉴权 + 限速 + 配额叠加 ----------
        store7 = os.path.join(base, "s7")
        os.makedirs(store7, exist_ok=True)
        port7 = free_port()
        server7 = start_listener(port7, store7,
                                 ("--auth-key", KEY, "--limit-rate", str(RATE),
                                  "--quota", str(2 * MIB)))
        servers.append(server7)
        host7 = ["--host", "127.0.0.1", "--port", str(port7),
                 "--store-dir", os.path.join(base, "client7"), "--auth-key", KEY]
        src7a = write_file(os.path.join(base, "c7a.bin"), pattern(MIB, 7))
        src7b = write_file(os.path.join(base, "c7b.bin"), pattern(3 * MIB // 2, 8))
        proc_a = run_client([*host7, "--send", src7a + "=c7a.bin"])
        proc_b = run_client([*host7, "--send", src7b + "=c7b.bin"])
        log7 = read_log(store7)
        ok = (proc_a.returncode == 0 and "鉴权通过" in proc_a.stdout
              and proc_b.returncode == 9 and "quota_exceeded" in proc_b.stdout
              and "unauthorized" not in proc_b.stdout
              and "传输限速已启用" in log7 and "配额已启用" in log7
              and os.path.exists(os.path.join(store7, "c7a.bin"))
              and not os.path.exists(os.path.join(store7, "c7b.bin")))
        record("C7 鉴权 + 限速 + 配额叠加", ok,
               "a=%s b=%s" % (proc_a.returncode, proc_b.returncode))

        # ---------- C8 客户端侧限速（pull 方向） ----------
        store8 = os.path.join(base, "s8")
        os.makedirs(store8, exist_ok=True)
        write_file(os.path.join(store8, "remote-big.bin"), big)
        port8 = free_port()
        server8 = start_listener(port8, store8)
        servers.append(server8)
        local8 = os.path.join(base, "client8")
        os.makedirs(local8, exist_ok=True)
        started = time.monotonic()
        proc = run_client(["--host", "127.0.0.1", "--port", str(port8),
                           "--store-dir", local8, "--limit-rate", str(RATE),
                           "--pull", "remote-big.bin=" + os.path.join(local8, "pulled.bin")])
        elapsed8 = time.monotonic() - started
        pulled8 = os.path.join(local8, "pulled.bin")
        ok = (proc.returncode == 0 and os.path.exists(pulled8)
              and sha256_file(pulled8) == big_sha
              and elapsed8 >= BIG_MIN_ELAPSED
              and "传输限速已启用" in proc.stdout)
        record("C8 客户端 --limit-rate 生效（pull）", ok,
               "rc=%s elapsed=%.2fs" % (proc.returncode, elapsed8))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP9 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
