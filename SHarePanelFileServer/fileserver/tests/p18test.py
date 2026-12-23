#!/usr/bin/env python3
"""P18 端到端验收：镜像模式完善（--dry-run 预览 + 空目录清理）。

覆盖：--dry-run 只输出待删清单（[DELETE_PLAN]）不改动、真实删除后清理变空的目录、
      非空目录保留、pull-dir 侧同样的预览/清理、幂等、不带 --delete 不清理、参数校验。

只依赖 Python 标准库。运行：python fileserver/tests/p18test.py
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
DELETE_PLAN_RE = re.compile(r"\[DELETE_PLAN\] op=(\S+) type=(\S+) path=(.*)$", re.MULTILINE)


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


def plans_of(output):
    return [(m.group(1), m.group(2), m.group(3)) for m in DELETE_PLAN_RE.finditer(output)]


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p18-")
    store = os.path.join(base, "server")
    os.makedirs(store, exist_ok=True)
    servers = []

    try:
        # ---------- C1 参数校验与帮助 ----------
        bad = []
        cases = [
            (["--host", "127.0.0.1", "--dry-run"], "dry-run"),
            (["--host", "127.0.0.1", "--dry-run", "--delete", "--send-dir", "a=b"], "delete"),
            (["--host", "127.0.0.1", "--dry-run", "--delete"], "delete"),
        ]
        for args, keyword in cases:
            proc = run_client(args)
            if proc.returncode != 1 or keyword not in proc.stdout:
                bad.append("%s rc=%s" % (" ".join(args), proc.returncode))
        helped = run_client(["--help"])
        if "--dry-run" not in helped.stdout:
            bad.append("--help 缺少 --dry-run")
        record("C1 --dry-run 参数校验与帮助", not bad, ";".join(bad))

        port = free_port()
        server = start_listener(port, store, ("--max-inbound", "8", "--max-outbound", "4"))
        servers.append(server)
        host_args = ["--host", "127.0.0.1", "--port", str(port),
                     "--store-dir", os.path.join(base, "client-store")]

        # ---------- C2 --dry-run：只列清单，不删远端，推送照常 ----------
        src2 = os.path.join(base, "src2")
        old2 = time.time() - 3600
        write_file(os.path.join(src2, "a.txt"), b"A" * 1000, old2)
        run_client([*host_args, "--remote-check", "--send-dir", src2 + "=dr2"])
        # 远端手工放入多余文件与多余目录
        write_file(os.path.join(store, "dr2", "extra.txt"), b"extra")
        write_file(os.path.join(store, "dr2", "ghost", "deep", "x.bin"), b"X" * 128)
        # 本地新增待推送文件，验证 dry-run 不影响传输
        write_file(os.path.join(src2, "new.bin"), b"NEW" * 300, old2)

        proc = run_client([*host_args, "--remote-check", "--delete", "--dry-run",
                           "--send-dir", src2 + "=dr2"])
        done = dir_done_of(proc.stdout)
        plans = plans_of(proc.stdout)
        planned_paths = sorted(p[2] for p in plans)
        dry_ok = (proc.returncode == 0 and done is not None
                  and done["deleted"] == "0"
                  and "DIR_DELETED" not in proc.stdout
                  and planned_paths == ["dr2/extra.txt", "dr2/ghost/deep/x.bin"]
                  and all(p[0] == "push-dir" and p[1] == "file" for p in plans)
                  and os.path.exists(os.path.join(store, "dr2", "extra.txt"))
                  and os.path.exists(os.path.join(store, "dr2", "ghost", "deep", "x.bin"))
                  and os.path.exists(os.path.join(store, "dr2", "new.bin")))
        record("C2 --dry-run 只输出待删清单且不改动远端", dry_ok,
               "rc=%s dir=%s plans=%s" % (proc.returncode, done, planned_paths))

        # ---------- C3 真实删除后清理变空的目录（多级） ----------
        proc = run_client([*host_args, "--remote-check", "--delete",
                           "--send-dir", src2 + "=dr2"])
        done = dir_done_of(proc.stdout)
        prune_ok = (proc.returncode == 0 and done is not None
                    and done["deleted"] == "2"
                    and not os.path.exists(os.path.join(store, "dr2", "extra.txt"))
                    and not os.path.exists(os.path.join(store, "dr2", "ghost"))
                    and read_file(os.path.join(store, "dr2", "a.txt")) == b"A" * 1000)
        record("C3 删除远端多余文件并清理变空的目录", prune_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C4 非空目录保留（远端） ----------
        src4 = os.path.join(base, "src4")
        old4 = time.time() - 3600
        write_file(os.path.join(src4, "d", "keep.txt"), b"KEEP" * 100, old4)
        write_file(os.path.join(src4, "top.txt"), b"TOP", old4)
        run_client([*host_args, "--remote-check", "--send-dir", src4 + "=dr4"])
        write_file(os.path.join(store, "dr4", "d", "drop.txt"), b"DROP")

        proc = run_client([*host_args, "--remote-check", "--delete",
                           "--send-dir", src4 + "=dr4"])
        done = dir_done_of(proc.stdout)
        keep_ok = (proc.returncode == 0 and done is not None
                   and done["deleted"] == "1"
                   and not os.path.exists(os.path.join(store, "dr4", "d", "drop.txt"))
                   and read_file(os.path.join(store, "dr4", "d", "keep.txt")) == b"KEEP" * 100)
        record("C4 非空目录保留（只删文件不删目录）", keep_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C5 pull-dir --dry-run：不改动本地 ----------
        rdir5 = os.path.join(store, "pd5")
        old5 = time.time() - 7200
        write_file(os.path.join(rdir5, "f1.txt"), b"F1" * 500, old5)
        local5 = os.path.join(base, "local5")
        write_file(os.path.join(local5, "f1.txt"), b"F1" * 500, old5)
        write_file(os.path.join(local5, "extra.txt"), b"extra")
        write_file(os.path.join(local5, "sub", "obsolete.txt"), b"obsolete")

        proc = run_client([*host_args, "--pull-dir", "pd5=" + local5, "--delete", "--dry-run"])
        done = dir_done_of(proc.stdout)
        pull_dry_ok = (proc.returncode == 0 and done is not None
                       and done["op"] == "pull-dir" and done["deleted"] == "0"
                       and "DIR_DELETED" not in proc.stdout
                       and len(plans_of(proc.stdout)) == 2
                       and os.path.exists(os.path.join(local5, "extra.txt"))
                       and os.path.exists(os.path.join(local5, "sub", "obsolete.txt")))
        record("C5 pull-dir --dry-run 只输出待删清单且不改动本地", pull_dry_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C6 pull-dir --delete：删除多余文件并清理空目录 ----------
        proc = run_client([*host_args, "--pull-dir", "pd5=" + local5, "--delete"])
        done = dir_done_of(proc.stdout)
        pull_prune_ok = (proc.returncode == 0 and done is not None
                         and done["deleted"] == "2"
                         and not os.path.exists(os.path.join(local5, "extra.txt"))
                         and not os.path.exists(os.path.join(local5, "sub"))
                         and read_file(os.path.join(local5, "f1.txt")) == b"F1" * 500)
        record("C6 pull-dir 删除多余文件并清理空目录", pull_prune_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C7 幂等：二次执行无删除、无计划 ----------
        proc = run_client([*host_args, "--pull-dir", "pd5=" + local5, "--delete"])
        done = dir_done_of(proc.stdout)
        idem_ok = (proc.returncode == 0 and done is not None
                   and done["deleted"] == "0" and not plans_of(proc.stdout))
        record("C7 二次执行幂等（无删除、无计划）", idem_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C8 非空目录保留（本地） ----------
        rdir8 = os.path.join(store, "pd8")
        old8 = time.time() - 7200
        write_file(os.path.join(rdir8, "mixed", "keep.txt"), b"KEEP" * 50, old8)
        local8 = os.path.join(base, "local8")
        write_file(os.path.join(local8, "mixed", "keep.txt"), b"KEEP" * 50, old8)
        write_file(os.path.join(local8, "mixed", "extra.txt"), b"extra")

        proc = run_client([*host_args, "--pull-dir", "pd8=" + local8, "--delete"])
        done = dir_done_of(proc.stdout)
        mixed_ok = (proc.returncode == 0 and done is not None
                    and done["deleted"] == "1"
                    and not os.path.exists(os.path.join(local8, "mixed", "extra.txt"))
                    and read_file(os.path.join(local8, "mixed", "keep.txt")) == b"KEEP" * 50)
        record("C8 本地非空目录保留", mixed_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C9 不带 --delete 时不删除、不清理空目录 ----------
        local9 = os.path.join(base, "local9")
        write_file(os.path.join(local9, "stale.txt"), b"stale")
        os.makedirs(os.path.join(local9, "emptydir"), exist_ok=True)
        proc = run_client([*host_args, "--pull-dir", "pd5=" + local9])
        done = dir_done_of(proc.stdout)
        legacy_ok = (proc.returncode == 0 and done is not None
                     and done["deleted"] == "0"
                     and os.path.exists(os.path.join(local9, "stale.txt"))
                     and os.path.isdir(os.path.join(local9, "emptydir")))
        record("C9 不带 --delete 时不删除且不清理空目录", legacy_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP18 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
