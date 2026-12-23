#!/usr/bin/env python3
"""P6 端到端验收：目录/清单批量同步（--send-dir / --pull-dir / op=list）。

只依赖 Python 标准库。运行：python fileserver/tests/p6test.py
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

SUMMARY_RE = re.compile(
    r"\[SUMMARY\] tasks=(\d+) ok=(\d+) failed=(\d+) skipped=(\d+) bytes=(\d+) "
    r"elapsed=([\d.]+)s exit=(\d+)"
)
DIR_DONE_RE = re.compile(
    r"\[DIR_DONE\] op=(\S+) files=(\d+) ok=(\d+) skipped=(\d+) failed=(\d+)"
    r"(?: code=(\S+))? dir=(.*)$",
    re.MULTILINE,
)

results = []


def record(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS " if ok else "FAIL ") + name + (("  -> " + detail) if detail else ""))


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


def dir_done_of(output):
    match = DIR_DONE_RE.search(output)
    if not match:
        return None
    keys = ["op", "files", "ok", "skipped", "failed", "code", "dir"]
    return dict(zip(keys, match.groups()))


def write_file(path, data):
    parent = os.path.dirname(path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(data)


def read_file(path):
    with open(path, "rb") as handle:
        return handle.read()


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p6-")
    server_store = os.path.join(base, "server")
    client_store = os.path.join(base, "client")
    local_src = os.path.join(base, "local-src")
    os.makedirs(server_store, exist_ok=True)
    os.makedirs(client_store, exist_ok=True)
    os.makedirs(local_src, exist_ok=True)

    port = free_port()
    server = None
    try:
        server = start_listener(port, server_store, ["--max-inbound", "8", "--max-outbound", "4"])
        host_args = ["--host", "127.0.0.1", "--port", str(port), "--store-dir", client_store]

        # ---------- 1. --send-dir：递归推送、保留结构、过滤临时文件 ----------
        src1 = os.path.join(local_src, "tree one")
        files1 = {
            "a.bin": os.urandom(1024 * 1024),
            "sub/b.bin": os.urandom(300 * 1024),
            "sub/deep/c c.bin": os.urandom(64 * 1024),
            "sub/.dot.bin": os.urandom(4096),
        }
        for rel, data in files1.items():
            write_file(os.path.join(src1, rel), data)
        write_file(os.path.join(src1, "sub/junk.bin.part"), b"partial")
        write_file(os.path.join(src1, "sub/junk.bin.part.meta"), b"{}")

        remote1 = "remote-tree one"
        proc = run_client([*host_args, "--send-dir", src1 + "=" + remote1])
        summary = summary_of(proc.stdout)
        done = dir_done_of(proc.stdout)
        ok = (proc.returncode == 0 and summary is not None and summary["ok"] == "4"
              and done is not None and done["op"] == "push-dir"
              and done["files"] == "4" and done["ok"] == "4" and done["failed"] == "0"
              and done["dir"] == remote1)
        if ok:
            for rel, data in files1.items():
                target = os.path.join(server_store, remote1.replace("/", os.sep), rel)
                ok = ok and os.path.exists(target) and sha256_file(target) == hashlib.sha256(data).hexdigest()
        ok = ok and not os.path.exists(os.path.join(server_store, remote1, "sub", "junk.bin.part"))
        ok = ok and not os.path.exists(os.path.join(server_store, remote1, "sub", "junk.bin.part.meta"))
        record("--send-dir 递归推送", ok, "rc=%s summary=%s dir=%s" % (proc.returncode, summary, done))

        # 缺省远端目录名 = 本地目录名
        src2 = os.path.join(local_src, "plain-dir")
        write_file(os.path.join(src2, "one.bin"), os.urandom(8192))
        proc = run_client([*host_args, "--send-dir", src2])
        done = dir_done_of(proc.stdout)
        ok = (proc.returncode == 0 and done is not None and done["dir"] == "plain-dir"
              and os.path.exists(os.path.join(server_store, "plain-dir", "one.bin")))
        record("--send-dir 缺省远端名", ok, "rc=%s dir=%s" % (proc.returncode, done))

        # 空目录：0 文件但成功
        src3 = os.path.join(local_src, "empty-dir")
        os.makedirs(src3, exist_ok=True)
        proc = run_client([*host_args, "--send-dir", src3])
        done = dir_done_of(proc.stdout)
        ok = (proc.returncode == 0 and done is not None and done["files"] == "0"
              and done["failed"] == "0")
        record("--send-dir 空目录", ok, "rc=%s dir=%s" % (proc.returncode, done))

        # 本地目录不存在 -> 退出码 4
        proc = run_client([*host_args, "--send-dir", os.path.join(local_src, "missing-dir")])
        ok = proc.returncode == 4 and "local_error" in proc.stdout
        record("--send-dir 本地缺失退出码 4", ok, "rc=%s" % proc.returncode)

        # ---------- 2. --pull-dir：远端清单 + 递归拉取 ----------
        seed = os.path.join(server_store, "seed")
        files2 = {
            "x.bin": os.urandom(700 * 1024),
            "nested/y.bin": os.urandom(120 * 1024),
            "nested/deep/z z.bin": os.urandom(20 * 1024),
        }
        for rel, data in files2.items():
            write_file(os.path.join(seed, rel), data)
        write_file(os.path.join(seed, "nested/y.bin.part"), b"partial")
        write_file(os.path.join(seed, "nested/y.bin.part.meta"), b"{}")

        local_root = os.path.join(client_store, "pulled-seed")
        proc = run_client([*host_args, "--pull-dir", "seed=" + local_root])
        summary = summary_of(proc.stdout)
        done = dir_done_of(proc.stdout)
        ok = (proc.returncode == 0 and summary is not None and summary["ok"] == "3"
              and done is not None and done["op"] == "pull-dir"
              and done["files"] == "3" and done["ok"] == "3" and done["failed"] == "0")
        if ok:
            for rel, data in files2.items():
                target = os.path.join(local_root, rel)
                ok = ok and os.path.exists(target) and sha256_file(target) == hashlib.sha256(data).hexdigest()
        ok = ok and not os.path.exists(os.path.join(local_root, "nested", "y.bin.part"))
        ok = ok and not os.path.exists(os.path.join(local_root, "nested", "y.bin.part.meta"))
        record("--pull-dir 递归拉取", ok, "rc=%s summary=%s dir=%s" % (proc.returncode, summary, done))

        # 二次执行：索引命中，全部跳过且不改写
        before = {}
        for rel in files2:
            path = os.path.join(local_root, rel)
            if os.path.exists(path):
                before[rel] = read_file(path)
        proc = run_client([*host_args, "--pull-dir", "seed=" + local_root])
        summary = summary_of(proc.stdout)
        done = dir_done_of(proc.stdout)
        ok = (proc.returncode == 0 and summary is not None
              and summary["skipped"] == "3" and summary["ok"] == "0"
              and done is not None and done["skipped"] == "3" and done["ok"] == "0")
        if ok:
            for rel, data in before.items():
                ok = ok and read_file(os.path.join(local_root, rel)) == data
        record("--pull-dir 增量跳过", ok, "rc=%s summary=%s dir=%s" % (proc.returncode, summary, done))

        # --overwrite：绕过索引重新覆盖
        write_file(os.path.join(local_root, "x.bin"), b"corrupted")
        proc = run_client([*host_args, "--overwrite", "--pull-dir", "seed=" + local_root])
        summary = summary_of(proc.stdout)
        ok = (proc.returncode == 0 and summary is not None and summary["ok"] == "3"
              and sha256_file(os.path.join(local_root, "x.bin"))
              == hashlib.sha256(files2["x.bin"]).hexdigest())
        record("--pull-dir --overwrite", ok, "rc=%s summary=%s" % (proc.returncode, summary))

        # 远端目录不存在 -> not_found，退出码 3
        proc = run_client([*host_args, "--pull-dir", "no-such-dir=" + os.path.join(client_store, "none")])
        ok = proc.returncode == 3 and "not_found" in proc.stdout
        record("--pull-dir 远端缺失退出码 3", ok, "rc=%s" % proc.returncode)

        # 远端路径是文件而非目录 -> 退出码 3
        proc = run_client([*host_args, "--pull-dir", "seed/x.bin=" + os.path.join(client_store, "file-as-dir")])
        ok = proc.returncode == 3 and "bad_request" in proc.stdout
        record("--pull-dir 目标是文件退出码 3", ok, "rc=%s" % proc.returncode)

        # v1 不支持目录同步 -> 参数错误 1
        proc = run_client([*host_args, "--proto", "1", "--pull-dir", "seed=" + os.path.join(client_store, "v1")])
        ok = proc.returncode == 1 and "proto 2" in proc.stdout
        record("--proto 1 拒绝目录同步", ok, "rc=%s" % proc.returncode)
    finally:
        if server is not None:
            stop_process(server)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP6 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + ", ".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
