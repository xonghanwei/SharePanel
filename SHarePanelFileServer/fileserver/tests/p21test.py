#!/usr/bin/env python3
"""P21 端到端验收：目录级限速（--limit-rate-dir）。

覆盖：参数校验与帮助、send-dir / pull-dir 生效、按相对路径最长前缀匹配、
      非匹配目录不受限、"." 表示同步根、并发子任务共享同一令牌桶、
      与 --limit-rate-task 取更严者。

只依赖 Python 标准库。运行：python fileserver/tests/p21test.py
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

results = []
DIR_DONE_RE = re.compile(
    r"\[DIR_DONE\] op=(\S+) files=(\d+) ok=(\d+) skipped=(\d+) failed=(\d+)"
    r"(?: code=(\S+))? dir=(.*)$",
    re.MULTILINE,
)

KB = 1024
RATE = 256 * KB          # 规则速率：256 KiB/s
ONE_MB = 1024 * KB

# 1 MiB @ 256 KiB/s：令牌桶初始容量 256 KiB，其余 768 KiB 需 3s
SLOW_MIN = 2.5           # 慢速运行的用时下限（秒）
FAST_MAX = 2.0           # 未限速运行的用时上限（秒）


def record(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS " if ok else "FAIL ") + name + (("  -> " + detail) if detail else ""))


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


def run_client(args, timeout=300):
    return subprocess.run(
        [SERVER_EXE, "--listen-port", "0", *args],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding="utf-8", errors="replace", timeout=timeout)


def run_timed(args, timeout=300):
    start = time.time()
    proc = run_client(args, timeout)
    return proc, time.time() - start


def write_file(path, data):
    parent = os.path.dirname(path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(data)


def dir_done_of(output):
    match = DIR_DONE_RE.search(output)
    if not match:
        return None
    return {
        "op": match.group(1),
        "files": int(match.group(2)),
        "ok": int(match.group(3)),
        "skipped": int(match.group(4)),
        "failed": int(match.group(5)),
        "code": match.group(6),
        "dir": match.group(7),
    }


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p21-")
    store = os.path.join(base, "server")
    os.makedirs(store, exist_ok=True)
    servers = []

    try:
        # ---------- C1 参数校验与帮助 ----------
        bad = []
        cases = [
            (["--send-dir", "a=b", "--limit-rate-dir", "slow"], "缺少 ="),
            (["--send-dir", "a=b", "--limit-rate-dir", "../up=1000"], "越出同步根"),
            (["--send-dir", "a=b", "--limit-rate-dir", "C:/Windows=1000"], "绝对路径"),
            (["--send-dir", "a=b", "--limit-rate-dir", "slow=0"], "0 速率"),
            (["--send", "a.txt=b.txt", "--limit-rate-dir", ".=1000"], "非目录任务"),
        ]
        for extra, label in cases:
            proc = run_client(["--host", "127.0.0.1", *extra])
            if proc.returncode != 1 or "--limit-rate-dir" not in proc.stdout:
                bad.append("%s rc=%s" % (label, proc.returncode))
        helped = run_client(["--help"])
        if "--limit-rate-dir" not in helped.stdout:
            bad.append("--help 缺少 --limit-rate-dir")
        record("C1 --limit-rate-dir 参数校验与帮助", not bad, ";".join(bad))

        port = free_port()
        server = start_listener(port, store, ("--max-threads", "20",
                                             "--max-inbound", "12", "--max-outbound", "8"))
        servers.append(server)
        host_args = ["--host", "127.0.0.1", "--port", str(port),
                     "--store-dir", os.path.join(base, "client-store")]

        # ---------- C2 send-dir 目录限速生效 ----------
        src2 = os.path.join(base, "src2")
        write_file(os.path.join(src2, "root.bin"), b"R" * ONE_MB)
        write_file(os.path.join(src2, "slow", "a.bin"), b"A" * ONE_MB)
        proc, elapsed = run_timed([*host_args, "--limit-rate-dir", "slow=%d" % RATE,
                                   "--send-dir", src2 + "=rate2"])
        done = dir_done_of(proc.stdout)
        ok2 = (proc.returncode == 0 and done is not None and done["files"] == 2
               and done["ok"] == 2 and elapsed >= SLOW_MIN)
        record("C2 send-dir 命中目录限速", ok2,
               "rc=%s elapsed=%.1fs dir=%s" % (proc.returncode, elapsed, done))

        # ---------- C3 非匹配目录不受限 ----------
        proc, elapsed3 = run_timed([*host_args, "--limit-rate-dir", "other=%d" % RATE,
                                    "--send-dir", src2 + "=rate3"])
        done3 = dir_done_of(proc.stdout)
        ok3 = (proc.returncode == 0 and done3 is not None and done3["files"] == 2
               and done3["ok"] == 2 and elapsed3 <= FAST_MAX)
        record("C3 非匹配目录不受限", ok3,
               "rc=%s elapsed=%.1fs" % (proc.returncode, elapsed3))

        # ---------- C4 按路径段最长前缀匹配 ----------
        src4 = os.path.join(base, "src4")
        write_file(os.path.join(src4, "a", "b", "x.bin"), b"X" * ONE_MB)
        proc, quick = run_timed([*host_args, "--limit-rate-dir", "a=1048576",
                                 "--send-dir", src4 + "=rate4a"])
        proc, slow = run_timed([*host_args, "--limit-rate-dir", "a=1048576",
                                "--limit-rate-dir", "a/b=%d" % RATE,
                                "--send-dir", src4 + "=rate4b"])
        ok4 = (proc.returncode == 0 and quick <= FAST_MAX and slow >= SLOW_MIN
               and slow >= quick + 1.0)
        record("C4 最长前缀规则覆盖上层规则", ok4,
               "rc=%s quick=%.1fs slow=%.1fs" % (proc.returncode, quick, slow))

        # ---------- C5 "." 表示同步根 ----------
        src5 = os.path.join(base, "src5")
        write_file(os.path.join(src5, "deep", "y.bin"), b"Y" * ONE_MB)
        proc, elapsed5 = run_timed([*host_args, "--limit-rate-dir", ".=%d" % RATE,
                                    "--send-dir", src5 + "=rate5"])
        done5 = dir_done_of(proc.stdout)
        ok5 = (proc.returncode == 0 and done5 is not None and done5["ok"] == 1
               and elapsed5 >= SLOW_MIN)
        record("C5 规则 . 作用于同步根", ok5,
               "rc=%s elapsed=%.1fs" % (proc.returncode, elapsed5))

        # ---------- C6 并发子任务共享同一令牌桶 ----------
        src6 = os.path.join(base, "src6")
        for index in range(4):
            write_file(os.path.join(src6, "slow", "p%d.bin" % (index + 1)),
                       bytes([65 + index]) * (512 * KB))
        proc, elapsed6 = run_timed([*host_args, "--max-outbound", "5",
                                    "--max-inbound", "15",
                                    "--dir-parallel", "4",
                                    "--limit-rate-dir", "slow=%d" % RATE,
                                    "--send-dir", src6 + "=rate6"])
        done6 = dir_done_of(proc.stdout)
        # 2 MiB 共享 256 KiB/s，初始 256 KiB 额度 → 约 7s；若各自独立限速只需约 1.5s。
        ok6 = (proc.returncode == 0 and done6 is not None and done6["files"] == 4
               and done6["ok"] == 4 and elapsed6 >= 5.5)
        record("C6 并发子任务共享目录令牌桶", ok6,
               "rc=%s elapsed=%.1fs dir=%s" % (proc.returncode, elapsed6, done6))

        # ---------- C7 与 --limit-rate-task 取更严者 ----------
        src7 = os.path.join(base, "src7")
        write_file(os.path.join(src7, "slow", "z.bin"), b"Z" * ONE_MB)
        proc_a, elapsed_a = run_timed([*host_args, "--limit-rate-task", "1048576",
                                       "--limit-rate-dir", "slow=%d" % RATE,
                                       "--send-dir", src7 + "=rate7a"])
        proc_b, elapsed_b = run_timed([*host_args, "--limit-rate-task", str(RATE),
                                       "--limit-rate-dir", "slow=1048576",
                                       "--send-dir", src7 + "=rate7b"])
        ok7 = (proc_a.returncode == 0 and proc_b.returncode == 0
               and elapsed_a >= SLOW_MIN and elapsed_b >= SLOW_MIN)
        record("C7 目录限速与单任务限速取更严者", ok7,
               "dir_strict=%.1fs task_strict=%.1fs" % (elapsed_a, elapsed_b))

        # ---------- C8 pull-dir 目录限速生效 ----------
        remote8 = os.path.join(store, "rate8", "sub")
        write_file(os.path.join(remote8, "big.bin"), b"B" * ONE_MB)
        write_file(os.path.join(store, "rate8", "top.bin"), b"T" * ONE_MB)
        local8 = os.path.join(base, "local8")
        proc, elapsed8 = run_timed([*host_args, "--limit-rate-dir", "sub=%d" % RATE,
                                    "--pull-dir", "rate8=" + local8])
        done8 = dir_done_of(proc.stdout)
        ok8 = (proc.returncode == 0 and done8 is not None and done8["files"] == 2
               and done8["ok"] == 2 and elapsed8 >= SLOW_MIN
               and os.path.getsize(os.path.join(local8, "sub", "big.bin")) == ONE_MB)
        record("C8 pull-dir 命中目录限速", ok8,
               "rc=%s elapsed=%.1fs dir=%s" % (proc.returncode, elapsed8, done8))

        # ---------- C9 默认不传时行为不变 ----------
        src9 = os.path.join(base, "src9")
        write_file(os.path.join(src9, "slow", "n.bin"), b"N" * ONE_MB)
        proc, elapsed9 = run_timed([*host_args, "--send-dir", src9 + "=rate9"])
        done9 = dir_done_of(proc.stdout)
        ok9 = (proc.returncode == 0 and done9 is not None and done9["ok"] == 1
               and elapsed9 <= FAST_MAX)
        record("C9 未传 --limit-rate-dir 时不限速", ok9,
               "rc=%s elapsed=%.1fs" % (proc.returncode, elapsed9))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP21 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
