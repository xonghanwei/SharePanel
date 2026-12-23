#!/usr/bin/env python3
"""P10 端到端验收：细粒度限速（--limit-rate-task）与目录配额（--quota-dir）。

覆盖：参数校验、单连接限速实测、默认行为回归、全局+单连接叠加、
      目录配额放行/拒收、全局+目录双配额、外部写入的周期校准、
      客户端侧单任务限速（pull 方向）。

只依赖 Python 标准库。运行：python fileserver/tests/p10test.py
"""

import hashlib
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

MIB = 1024 * 1024
RATE = 1024 * 1024          # 1 MiB/s
BIG_SIZE = 6 * MIB
BIG_MIN_ELAPSED = 2.5       # 6 MiB @ 1 MiB/s
FREE_MAX_ELAPSED = 2.0
STACK_SIZE = 4 * MIB        # 4 MiB @ 1 MiB/s（单任务），全局 4 MiB/s 不构成瓶颈
STACK_MIN_ELAPSED = 2.0

results = []

SUMMARY_RE = re.compile(
    r"\[SUMMARY\] tasks=(\d+) ok=(\d+) failed=(\d+) skipped=(\d+) bytes=(\d+) "
    r"elapsed=([\d.]+)s exit=(\d+)"
)


def record(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS " if ok else "FAIL ") + name + (("  -> " + detail) if detail else ""))


def pattern(size, seed=0):
    unit = bytes((i * 37 + seed) & 0xFF for i in range(256))
    return (unit * (size // len(unit) + 1))[:size]


def sha256_file(path):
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


def write_file(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(data)
    return path


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p10-")
    servers = []

    try:
        # ---------- C1 参数校验 ----------
        p1 = run_client(["--listen-port", "0", "--limit-rate-task=-5"])
        p2 = run_client(["--listen-port", "0", "--quota-dir", "assets"])
        p3 = run_client(["--listen-port", "0", "--quota-dir", "../escape=1024"])
        p4 = run_client(["--listen-port", "0", "--quota-dir", "assets=0"])
        ok = (p1.returncode == 1 and "limit-rate-task" in p1.stdout
              and p2.returncode == 1 and "quota-dir" in p2.stdout
              and p3.returncode == 1 and "quota-dir" in p3.stdout
              and p4.returncode == 1 and "quota-dir" in p4.stdout)
        record("C1 新参数非法取值被拒", ok,
               "rc=%s/%s/%s/%s" % (p1.returncode, p2.returncode, p3.returncode, p4.returncode))

        big = pattern(BIG_SIZE)
        big_src = write_file(os.path.join(base, "big.bin"), big)
        big_sha = sha256_file(big_src)

        # ---------- C2 单连接限速生效（服务端 push 方向） ----------
        store2 = os.path.join(base, "s2")
        os.makedirs(store2, exist_ok=True)
        port2 = free_port()
        server2 = start_listener(port2, store2, ("--limit-rate-task", str(RATE)))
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
              and "单连接限速已启用" in read_log(store2))
        record("C2 服务端 --limit-rate-task 生效（push）", ok,
               "rc=%s elapsed=%.2fs" % (proc.returncode, elapsed2))

        # ---------- C3 默认行为回归 ----------
        store3 = os.path.join(base, "s3")
        os.makedirs(store3, exist_ok=True)
        port3 = free_port()
        server3 = start_listener(port3, store3)
        servers.append(server3)
        started = time.monotonic()
        proc = run_client(["--host", "127.0.0.1", "--port", str(port3),
                           "--store-dir", os.path.join(base, "client3"),
                           "--send", big_src + "=big.bin"])
        elapsed3 = time.monotonic() - started
        log3 = read_log(store3)
        ok = (proc.returncode == 0
              and sha256_file(os.path.join(store3, "big.bin")) == big_sha
              and elapsed3 < FREE_MAX_ELAPSED
              and "单连接限速已启用" not in log3
              and "配额已启用" not in log3 and "目录配额已启用" not in log3)
        record("C3 默认（不传新参数）行为回归", ok,
               "rc=%s elapsed=%.2fs" % (proc.returncode, elapsed3))

        # ---------- C4 全局 + 单连接叠加：单连接是瓶颈 ----------
        store4 = os.path.join(base, "s4")
        os.makedirs(store4, exist_ok=True)
        port4 = free_port()
        server4 = start_listener(port4, store4,
                                 ("--limit-rate", str(4 * MIB),
                                  "--limit-rate-task", str(RATE)))
        servers.append(server4)
        stack_src = write_file(os.path.join(base, "stack.bin"), pattern(STACK_SIZE, 9))
        started = time.monotonic()
        proc = run_client(["--host", "127.0.0.1", "--port", str(port4),
                           "--store-dir", os.path.join(base, "client4"),
                           "--send", stack_src + "=stack.bin"])
        elapsed4 = time.monotonic() - started
        log4 = read_log(store4)
        ok = (proc.returncode == 0
              and sha256_file(os.path.join(store4, "stack.bin")) == sha256_file(stack_src)
              and elapsed4 >= STACK_MIN_ELAPSED
              and "传输限速已启用" in log4 and "单连接限速已启用" in log4)
        record("C4 全局 + 单连接限速叠加", ok,
               "rc=%s elapsed=%.2fs" % (proc.returncode, elapsed4))

        # ---------- C5 目录配额：仅约束指定目录 ----------
        store5 = os.path.join(base, "s5")
        os.makedirs(store5, exist_ok=True)
        port5 = free_port()
        server5 = start_listener(port5, store5, ("--quota-dir", "assets=%d" % MIB))
        servers.append(server5)
        host5 = ["--host", "127.0.0.1", "--port", str(port5),
                 "--store-dir", os.path.join(base, "client5")]
        src5a = write_file(os.path.join(base, "src5a.bin"), pattern(800 * 1024, 11))
        src5b = write_file(os.path.join(base, "src5b.bin"), pattern(512 * 1024, 12))
        src5c = write_file(os.path.join(base, "src5c.bin"), pattern(800 * 1024, 13))
        pa = run_client([*host5, "--send", src5a + "=assets/a.bin"])
        pb = run_client([*host5, "--send", src5b + "=assets/b.bin"])
        pc = run_client([*host5, "--send", src5c + "=other/o.bin"])
        log5 = read_log(store5)
        ok = (pa.returncode == 0 and pb.returncode == 9
              and "quota_exceeded" in pb.stdout
              and pc.returncode == 0
              and os.path.exists(os.path.join(store5, "assets", "a.bin"))
              and not os.path.exists(os.path.join(store5, "assets", "b.bin"))
              and os.path.exists(os.path.join(store5, "other", "o.bin"))
              and "目录配额已启用" in log5 and "assets ≤ 1.0 MB" in log5
              and "scope=assets" in log5)
        record("C5 目录配额放行 / 拒收", ok,
               "a=%s b=%s other=%s" % (pa.returncode, pb.returncode, pc.returncode))

        # ---------- C6 全局 + 目录双配额 ----------
        store6 = os.path.join(base, "s6")
        os.makedirs(store6, exist_ok=True)
        port6 = free_port()
        server6 = start_listener(port6, store6,
                                 ("--quota", str(8 * MIB), "--quota-dir", "assets=%d" % MIB))
        servers.append(server6)
        host6 = ["--host", "127.0.0.1", "--port", str(port6),
                 "--store-dir", os.path.join(base, "client6")]
        sa = write_file(os.path.join(base, "src6a.bin"), pattern(MIB, 21))
        sb = write_file(os.path.join(base, "src6b.bin"), pattern(2 * MIB, 22))
        sc = write_file(os.path.join(base, "src6c.bin"), pattern(1024, 23))
        sd = write_file(os.path.join(base, "src6d.bin"), pattern(6 * MIB, 24))
        pa = run_client([*host6, "--send", sa + "=assets/a.bin"])
        pb = run_client([*host6, "--send", sb + "=root.bin"])
        pc = run_client([*host6, "--send", sc + "=assets/c.bin"])
        pd = run_client([*host6, "--send", sd + "=root2.bin"])
        log6 = read_log(store6)
        ok = (pa.returncode == 0 and pb.returncode == 0
              and pc.returncode == 9 and pd.returncode == 9
              and "scope=assets" in log6 and "scope=global" in log6)
        record("C6 全局 + 目录双配额", ok,
               "a=%s b=%s c=%s d=%s" % (pa.returncode, pb.returncode,
                                        pc.returncode, pd.returncode))

        # ---------- C7 周期校准：外部写入 / 删除都能反映 ----------
        store7 = os.path.join(base, "s7")
        os.makedirs(store7, exist_ok=True)
        port7 = free_port()
        server7 = start_listener(port7, store7,
                                 ("--quota", str(MIB), "--quota-refresh", "1"))
        servers.append(server7)
        host7 = ["--host", "127.0.0.1", "--port", str(port7),
                 "--store-dir", os.path.join(base, "client7")]
        external = write_file(os.path.join(store7, "external.bin"), pattern(900 * 1024, 31))
        time.sleep(2.5)
        src7 = write_file(os.path.join(base, "src7.bin"), pattern(512 * 1024, 32))
        pa = run_client([*host7, "--send", src7 + "=pushed.bin"])
        os.remove(external)
        time.sleep(2.5)
        pb = run_client([*host7, "--send", src7 + "=pushed.bin"])
        ok = (pa.returncode == 9 and "quota_exceeded" in pa.stdout
              and pb.returncode == 0
              and os.path.exists(os.path.join(store7, "pushed.bin")))
        record("C7 --quota-refresh 周期校准", ok,
               "before_delete=%s after_delete=%s" % (pa.returncode, pb.returncode))

        # ---------- C8 客户端侧单任务限速（pull） ----------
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
                           "--store-dir", local8, "--limit-rate-task", str(RATE),
                           "--pull", "remote-big.bin=" + os.path.join(local8, "pulled.bin")])
        elapsed8 = time.monotonic() - started
        pulled8 = os.path.join(local8, "pulled.bin")
        ok = (proc.returncode == 0 and os.path.exists(pulled8)
              and sha256_file(pulled8) == big_sha
              and elapsed8 >= BIG_MIN_ELAPSED
              and "单连接限速已启用" in proc.stdout)
        record("C8 客户端 --limit-rate-task 生效（pull）", ok,
               "rc=%s elapsed=%.2fs" % (proc.returncode, elapsed8))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP10 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
