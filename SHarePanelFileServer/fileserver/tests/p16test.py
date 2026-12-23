#!/usr/bin/env python3
"""P16 端到端验收：send-dir 远端差异比对（--remote-check）。

覆盖：首次全量推送与 mtime 保留、二次全跳过、远端单文件变更只重推该文件、
      --sync-hash 识别同大小同 mtime 的内容变更、远端目录不存在按空清单处理、
      --overwrite 强制全部推送、v2 对端兼容、远端多余文件不删除、参数校验。

只依赖 Python 标准库。运行：python fileserver/tests/p16test.py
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
    r"\[DIR_DONE\] op=(\S+) files=(\d+) ok=(\d+) skipped=(\d+) failed=(\d+)")
SUMMARY_RE = re.compile(
    r"\[SUMMARY\] tasks=(\d+) ok=(\d+) failed=(\d+) skipped=(\d+) bytes=(\d+) "
    r"elapsed=([\d.]+)s exit=(\d+)")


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


def run_client(args, timeout=240):
    return subprocess.run(
        [SERVER_EXE, "--listen-port", "0", *args],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding="utf-8", errors="replace", timeout=timeout)


def write_file(path, data, mtime=None):
    parent = os.path.dirname(path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(data)
    if mtime is not None:
        os.utime(path, (mtime, mtime))


def read_file(path):
    with open(path, "rb") as handle:
        return handle.read()


def dir_done_of(output):
    match = DIR_DONE_RE.search(output)
    if not match:
        return None
    keys = ["op", "files", "ok", "skipped", "failed"]
    return dict(zip(keys, match.groups()))


def summary_of(output):
    match = SUMMARY_RE.search(output)
    if not match:
        return None
    keys = ["tasks", "ok", "failed", "skipped", "bytes", "elapsed", "exit"]
    return dict(zip(keys, match.groups()))


def mtime_close(path, expected, tolerance=2.0):
    try:
        return abs(os.stat(path).st_mtime - expected) <= tolerance
    except OSError:
        return False


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p16-")
    store = os.path.join(base, "server")
    os.makedirs(store, exist_ok=True)
    servers = []

    try:
        # ---------- C1 参数校验与帮助 ----------
        bad = []
        cases = [
            (["--remote-check"], "remote-check"),
            (["--host", "127.0.0.1", "--sync-hash", "--send-dir", "a=b"], "sync-hash"),
        ]
        for args, keyword in cases:
            proc = run_client(args)
            if proc.returncode != 1 or keyword not in proc.stdout:
                bad.append("%s rc=%s" % (" ".join(args), proc.returncode))
        helped = run_client(["--help"])
        for option in ("--remote-check", "--sync-hash"):
            if option not in helped.stdout:
                bad.append("--help 缺少 " + option)
        record("C1 --remote-check 参数校验与帮助", not bad, ";".join(bad))

        port = free_port()
        server = start_listener(port, store, ("--max-inbound", "8", "--max-outbound", "4"))
        servers.append(server)
        host_args = ["--host", "127.0.0.1", "--port", str(port),
                     "--store-dir", os.path.join(base, "client-store")]

        # ---------- C2 首次全量推送并保留 mtime ----------
        src2 = os.path.join(base, "src2")
        old2 = time.time() - 3600
        write_file(os.path.join(src2, "a.txt"), b"A" * 1000, old2)
        write_file(os.path.join(src2, "sub", "b.bin"), b"B" * 2048, old2)

        proc = run_client([*host_args, "--remote-check", "--send-dir", src2 + "=rc2"])
        done = dir_done_of(proc.stdout)
        remote2 = os.path.join(store, "rc2")
        first_ok = (proc.returncode == 0 and done is not None
                    and done["files"] == "2" and done["ok"] == "2" and done["skipped"] == "0"
                    and read_file(os.path.join(remote2, "a.txt")) == b"A" * 1000
                    and read_file(os.path.join(remote2, "sub", "b.bin")) == b"B" * 2048)
        mtime_ok = (first_ok
                    and mtime_close(os.path.join(remote2, "a.txt"), old2)
                    and mtime_close(os.path.join(remote2, "sub", "b.bin"), old2))
        record("C2 --remote-check 首次全量推送并保留源 mtime", first_ok and mtime_ok,
               "rc=%s dir=%s mtime=%s" % (proc.returncode, done, mtime_ok))

        # ---------- C3 二次推送全部跳过 ----------
        before3 = os.stat(os.path.join(remote2, "a.txt")).st_mtime_ns
        proc = run_client([*host_args, "--remote-check", "--send-dir", src2 + "=rc2"])
        done = dir_done_of(proc.stdout)
        summary = summary_of(proc.stdout)
        second_ok = (proc.returncode == 0 and done is not None
                     and done["files"] == "0" and done["ok"] == "0" and done["skipped"] == "2"
                     and summary is not None and summary["skipped"] == "2"
                     and os.stat(os.path.join(remote2, "a.txt")).st_mtime_ns == before3)
        record("C3 二次推送按 size+mtime 全部跳过（不再建立传输连接）", second_ok,
               "rc=%s dir=%s summary=%s" % (proc.returncode, done, summary))

        # ---------- C4 远端单文件变更只重推该文件 ----------
        before4 = os.stat(os.path.join(remote2, "sub", "b.bin")).st_mtime_ns
        write_file(os.path.join(remote2, "a.txt"), b"Z" * 1000)
        proc = run_client([*host_args, "--remote-check", "--send-dir", src2 + "=rc2"])
        done = dir_done_of(proc.stdout)
        fourth_ok = (proc.returncode == 0 and done is not None
                     and done["files"] == "1" and done["ok"] == "1" and done["skipped"] == "1"
                     and read_file(os.path.join(remote2, "a.txt")) == b"A" * 1000
                     and os.stat(os.path.join(remote2, "sub", "b.bin")).st_mtime_ns == before4
                     and mtime_close(os.path.join(remote2, "a.txt"), old2))
        record("C4 远端单文件变更：只重推该文件并恢复 mtime", fourth_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C5 远端多余文件不删除 ----------
        write_file(os.path.join(remote2, "extra.txt"), b"keep-me")
        proc = run_client([*host_args, "--remote-check", "--send-dir", src2 + "=rc2"])
        done = dir_done_of(proc.stdout)
        extra_ok = (proc.returncode == 0 and done is not None
                    and done["files"] == "0" and done["skipped"] == "2"
                    and read_file(os.path.join(remote2, "extra.txt")) == b"keep-me")
        record("C5 远端多余文件保持原样（不做删除同步）", extra_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C6 --sync-hash 识别同大小同 mtime 的内容变更 ----------
        src6 = os.path.join(base, "src6")
        old6 = time.time() - 7200
        write_file(os.path.join(src6, "h1.bin"), b"X" * 4096, old6)
        proc = run_client([*host_args, "--remote-check", "--send-dir", src6 + "=rc6"])
        first6 = (proc.returncode == 0
                  and read_file(os.path.join(store, "rc6", "h1.bin")) == b"X" * 4096)

        # 同大小、同 mtime、内容不同：size+mtime 会误判为最新。
        write_file(os.path.join(src6, "h1.bin"), b"Y" * 4096, old6)
        proc = run_client([*host_args, "--remote-check", "--send-dir", src6 + "=rc6"])
        done = dir_done_of(proc.stdout)
        false_positive = (proc.returncode == 0 and done is not None
                          and done["files"] == "0" and done["skipped"] == "1"
                          and read_file(os.path.join(store, "rc6", "h1.bin")) == b"X" * 4096)

        proc = run_client([*host_args, "--remote-check", "--sync-hash",
                           "--send-dir", src6 + "=rc6"])
        done = dir_done_of(proc.stdout)
        hash_ok = (proc.returncode == 0 and done is not None
                   and done["files"] == "1" and done["ok"] == "1"
                   and read_file(os.path.join(store, "rc6", "h1.bin")) == b"Y" * 4096)
        record("C6 --sync-hash 识别同大小同 mtime 的内容变更",
               first6 and false_positive and hash_ok,
               "first=%s fallback=%s hash=%s" % (first6, false_positive, hash_ok))

        # ---------- C7 --overwrite 强制全部推送 ----------
        proc = run_client([*host_args, "--remote-check", "--overwrite",
                           "--send-dir", src2 + "=rc2"])
        done = dir_done_of(proc.stdout)
        overwrite_ok = (proc.returncode == 0 and done is not None
                        and done["files"] == "2" and done["ok"] == "2"
                        and done["skipped"] == "0")
        record("C7 --overwrite 强制全部推送（跳过远端比对）", overwrite_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C8 远端目录不存在按空清单处理 ----------
        src8 = os.path.join(base, "src8")
        write_file(os.path.join(src8, "n1.txt"), b"n1")
        write_file(os.path.join(src8, "n2.txt"), b"n2")
        proc = run_client([*host_args, "--remote-check", "--send-dir", src8 + "=rc8-new"])
        done = dir_done_of(proc.stdout)
        notfound_ok = (proc.returncode == 0 and done is not None
                       and done["files"] == "2" and done["ok"] == "2"
                       and done["skipped"] == "0"
                       and os.path.exists(os.path.join(store, "rc8-new", "n1.txt")))
        record("C8 远端目录不存在：按空清单全量推送", notfound_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C9 v2 对端兼容 ----------
        src9 = os.path.join(base, "src9")
        write_file(os.path.join(src9, "v2.txt"), b"v2" * 100, old2)
        proc = run_client([*host_args, "--proto", "2", "--remote-check",
                           "--send-dir", src9 + "=rc9"])
        done1 = dir_done_of(proc.stdout)
        proc = run_client([*host_args, "--proto", "2", "--remote-check",
                           "--send-dir", src9 + "=rc9"])
        done2 = dir_done_of(proc.stdout)
        v2_ok = (done1 is not None and done1["files"] == "1" and done1["ok"] == "1"
                 and done2 is not None and done2["files"] == "0" and done2["skipped"] == "1")
        record("C9 --proto 2 对端仍可进行远端比对", v2_ok,
               "first=%s second=%s" % (done1, done2))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP16 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
