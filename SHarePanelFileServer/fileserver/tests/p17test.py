#!/usr/bin/env python3
"""P17 端到端验收：目录镜像删除同步（--delete）。

覆盖：send-dir --remote-check --delete 删除远端多余文件、幂等、--exclude 保护、
      pull-dir --delete 删除本地多余文件、不带 --delete 不删除、参数校验。

只依赖 Python 标准库。运行：python fileserver/tests/p17test.py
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
# [DIR_DONE] 文本格式自 P6 起冻结，deleted 单独通过 [DIR_DELETED]（仅 deleted>0 时输出）。
DIR_DONE_RE = re.compile(
    r"\[DIR_DONE\] op=(\S+) files=(\d+) ok=(\d+) skipped=(\d+) failed=(\d+)"
    r"(?: code=(\S+))? dir=(.*)$",
    re.MULTILINE,
)
DIR_DELETED_RE = re.compile(r"\[DIR_DELETED\] op=(\S+) deleted=(\d+) dir=(.*)$", re.MULTILINE)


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
    result = {
        "op": match.group(1),
        "files": match.group(2),
        "ok": match.group(3),
        "skipped": match.group(4),
        "failed": match.group(5),
        "deleted": "0",
    }
    deleted = DIR_DELETED_RE.search(output)
    if deleted:
        result["deleted"] = deleted.group(2)
    return result


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p17-")
    store = os.path.join(base, "server")
    os.makedirs(store, exist_ok=True)
    servers = []

    try:
        # ---------- C1 参数校验与帮助 ----------
        bad = []
        cases = [
            (["--delete"], "delete"),
            (["--host", "127.0.0.1", "--delete", "--send-dir", "a=b"], "delete"),
            (["--host", "127.0.0.1", "--delete", "--remote-check"], "remote-check"),
        ]
        for args, keyword in cases:
            proc = run_client(args)
            if proc.returncode != 1 or keyword not in proc.stdout:
                bad.append("%s rc=%s" % (" ".join(args), proc.returncode))
        helped = run_client(["--help"])
        if "--delete" not in helped.stdout:
            bad.append("--help 缺少 --delete")
        record("C1 --delete 参数校验与帮助", not bad, ";".join(bad))

        port = free_port()
        server = start_listener(port, store, ("--max-inbound", "8", "--max-outbound", "4"))
        servers.append(server)
        host_args = ["--host", "127.0.0.1", "--port", str(port),
                     "--store-dir", os.path.join(base, "client-store")]

        # ---------- C2 send-dir --remote-check --delete 删除远端多余文件并幂等 ----------
        src2 = os.path.join(base, "src2")
        old2 = time.time() - 3600
        write_file(os.path.join(src2, "a.txt"), b"A" * 1000, old2)
        write_file(os.path.join(src2, "sub", "b.bin"), b"B" * 2048, old2)
        write_file(os.path.join(src2, "old.txt"), b"OLD" * 100, old2)

        proc = run_client([*host_args, "--remote-check", "--send-dir", src2 + "=md2"])
        first_ok = (proc.returncode == 0
                    and os.path.exists(os.path.join(store, "md2", "old.txt")))

        # 本地删除 old.txt 后镜像同步：远端多余文件应被删除
        os.remove(os.path.join(src2, "old.txt"))
        proc = run_client([*host_args, "--remote-check", "--delete",
                           "--send-dir", src2 + "=md2"])
        done = dir_done_of(proc.stdout)
        mirror_ok = (proc.returncode == 0 and done is not None
                     and done["files"] == "0" and done["skipped"] == "2"
                     and done["deleted"] == "1"
                     and not os.path.exists(os.path.join(store, "md2", "old.txt"))
                     and read_file(os.path.join(store, "md2", "a.txt")) == b"A" * 1000
                     and read_file(os.path.join(store, "md2", "sub", "b.bin")) == b"B" * 2048)

        # 再跑一次：已镜像，无删除
        proc = run_client([*host_args, "--remote-check", "--delete",
                           "--send-dir", src2 + "=md2"])
        done = dir_done_of(proc.stdout)
        idem_ok = (proc.returncode == 0 and done is not None
                   and done["deleted"] == "0" and done["skipped"] == "2")
        record("C2 send-dir --delete 删除远端多余文件且幂等", first_ok and mirror_ok and idem_ok,
               "first=%s mirror=%s idem=%s" % (first_ok, mirror_ok, idem_ok))

        # ---------- C3 不带 --delete 时不删除远端多余文件 ----------
        write_file(os.path.join(store, "md2", "manual.txt"), b"manual")
        proc = run_client([*host_args, "--remote-check", "--send-dir", src2 + "=md2"])
        done = dir_done_of(proc.stdout)
        keep_ok = (proc.returncode == 0 and done is not None
                   and done["deleted"] == "0"
                   and os.path.exists(os.path.join(store, "md2", "manual.txt")))
        record("C3 不带 --delete 时远端多余文件保持原样", keep_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C4 --exclude 规则保护的远端文件不被删除 ----------
        write_file(os.path.join(store, "md2", "debug.log"), b"log-data")
        os.remove(os.path.join(store, "md2", "manual.txt"))
        proc = run_client([*host_args, "--remote-check", "--delete",
                           "--exclude", "*.log", "--send-dir", src2 + "=md2"])
        done = dir_done_of(proc.stdout)
        exclude_ok = (proc.returncode == 0 and done is not None
                      and done["deleted"] == "0"
                      and read_file(os.path.join(store, "md2", "debug.log")) == b"log-data")
        record("C4 --exclude 命中的远端文件不被删除", exclude_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C5 pull-dir --delete 删除本地多余文件 ----------
        rdir5 = os.path.join(store, "pd5")
        old5 = time.time() - 7200
        write_file(os.path.join(rdir5, "f1.txt"), b"F1" * 500, old5)
        write_file(os.path.join(rdir5, "f2.bin"), b"F2" * 1500, old5)

        local5 = os.path.join(base, "local5")
        write_file(os.path.join(local5, "f1.txt"), b"F1" * 500, old5)
        write_file(os.path.join(local5, "extra.txt"), b"extra")
        write_file(os.path.join(local5, "sub", "obsolete.txt"), b"obsolete")

        proc = run_client([*host_args, "--pull-dir", "pd5=" + local5, "--delete"])
        done = dir_done_of(proc.stdout)
        pull_ok = (proc.returncode == 0 and done is not None
                   and done["op"] == "pull-dir"
                   and done["deleted"] == "2"
                   and not os.path.exists(os.path.join(local5, "extra.txt"))
                   and not os.path.exists(os.path.join(local5, "sub", "obsolete.txt"))
                   and read_file(os.path.join(local5, "f1.txt")) == b"F1" * 500
                   and read_file(os.path.join(local5, "f2.bin")) == b"F2" * 1500)
        record("C5 pull-dir --delete 删除本地多余文件", pull_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C6 pull-dir --exclude 保护的本地文件不被删除 ----------
        write_file(os.path.join(local5, "keep.log"), b"keep")
        write_file(os.path.join(local5, "junk2.txt"), b"junk")
        proc = run_client([*host_args, "--pull-dir", "pd5=" + local5, "--delete",
                           "--exclude", "*.log"])
        done = dir_done_of(proc.stdout)
        pull_ex_ok = (proc.returncode == 0 and done is not None
                      and done["deleted"] == "1"
                      and not os.path.exists(os.path.join(local5, "junk2.txt"))
                      and read_file(os.path.join(local5, "keep.log")) == b"keep")
        record("C6 pull-dir --exclude 命中的本地文件不被删除", pull_ex_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C7 pull-dir 幂等：第二次无删除 ----------
        proc = run_client([*host_args, "--pull-dir", "pd5=" + local5, "--delete",
                           "--exclude", "*.log"])
        done = dir_done_of(proc.stdout)
        idem2_ok = (proc.returncode == 0 and done is not None
                    and done["deleted"] == "0" and done["skipped"] == "2")
        record("C7 pull-dir --delete 幂等（二次执行无删除）", idem2_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C8 send-dir 镜像：远端目录不存在时无删除且全量推送 ----------
        src8 = os.path.join(base, "src8")
        write_file(os.path.join(src8, "n1.txt"), b"n1")
        proc = run_client([*host_args, "--remote-check", "--delete",
                           "--send-dir", src8 + "=md8-new"])
        done = dir_done_of(proc.stdout)
        fresh_ok = (proc.returncode == 0 and done is not None
                    and done["files"] == "1" and done["ok"] == "1"
                    and done["deleted"] == "0"
                    and os.path.exists(os.path.join(store, "md8-new", "n1.txt")))
        record("C8 远端目录不存在：全量推送且无删除", fresh_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C9 --overwrite 跳过比对时不删除 ----------
        write_file(os.path.join(store, "md2", "stay.txt"), b"stay")
        proc = run_client([*host_args, "--remote-check", "--delete", "--overwrite",
                           "--exclude", "*.log", "--send-dir", src2 + "=md2"])
        done = dir_done_of(proc.stdout)
        ow_ok = (proc.returncode == 0 and done is not None
                 and done["files"] == "2" and done["ok"] == "2"
                 and done["deleted"] == "0"
                 and os.path.exists(os.path.join(store, "md2", "stay.txt")))
        record("C9 --overwrite 强制全量推送时不执行删除", ow_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP17 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
