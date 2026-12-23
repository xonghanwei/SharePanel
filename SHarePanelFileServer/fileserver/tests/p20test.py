#!/usr/bin/env python3
"""P20 端到端验收：统一线程预算与目录内传输顺序。

覆盖：--order-by/--order-desc 参数校验与帮助、name/size/mtime 升序与降序、
      send-dir 与 pull-dir 两侧排序、目录并发窗口受 --max-outbound 约束
      （整个目录任务最多占用 maxOutbound 个出站线程）。

只依赖 Python 标准库。运行：python fileserver/tests/p20test.py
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
FILE_DONE_RE = re.compile(
    r"\[FILE_DONE\] sid=\S+ op=(\S+) file=(\S+) size=(\d+) status=(\S+)")
LOG_SESSION_RE = re.compile(
    r"^\[(\d\d):(\d\d):(\d\d\.\d{3})\] \[S:([0-9a-f]+)\] (.*)$", re.MULTILINE)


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
    return {
        "op": match.group(1),
        "files": int(match.group(2)),
        "ok": int(match.group(3)),
        "skipped": int(match.group(4)),
        "failed": int(match.group(5)),
        "code": match.group(6),
        "dir": match.group(7),
    }


def basenames_in_order(output, op_name=None):
    """按 [FILE_DONE] 出现顺序返回 basename 列表（可限定 push/pull）。"""
    names = []
    for match in FILE_DONE_RE.finditer(output):
        if op_name is not None and match.group(1) != op_name:
            continue
        names.append(os.path.basename(match.group(2).replace("\\", "/")))
    return names


def log_offset(path):
    try:
        return os.path.getsize(path)
    except OSError:
        return 0


def log_slice(path, offset):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            handle.seek(offset)
            return handle.read()
    except OSError:
        return ""


def session_intervals(log_text, op_name):
    sessions = {}
    for match in LOG_SESSION_RE.finditer(log_text):
        stamp = (int(match.group(1)) * 3600 + int(match.group(2)) * 60
                 + float(match.group(3)))
        sid = match.group(4)
        body = match.group(5)
        entry = sessions.setdefault(sid, {"first": stamp, "last": stamp, "op": None})
        entry["first"] = min(entry["first"], stamp)
        entry["last"] = max(entry["last"], stamp)
        if "请求：op=" in body:
            entry["op"] = body.split("请求：op=", 1)[1].split()[0]
    return [(v["first"], v["last"]) for v in sessions.values() if v["op"] == op_name]


def max_concurrency(intervals):
    """扫描线统计同一时刻的最大重叠会话数。"""
    events = []
    for start, end in intervals:
        events.append((start, 1))
        events.append((end, -1))
    events.sort()
    current = 0
    peak = 0
    for _, delta in events:
        current += delta
        peak = max(peak, current)
    return peak


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p20-")
    store = os.path.join(base, "server")
    os.makedirs(store, exist_ok=True)
    log_path = store.rstrip("\\/") + ".log"
    servers = []

    try:
        # ---------- C1 参数校验与帮助 ----------
        bad = []
        proc = run_client(["--host", "127.0.0.1", "--order-by", "bogus",
                           "--send-dir", "a=b"])
        if proc.returncode != 1 or "--order-by" not in proc.stdout:
            bad.append("非法取值 rc=%s" % proc.returncode)
        proc = run_client(["--host", "127.0.0.1", "--order-by", "size",
                           "--send", "a.txt=b.txt"])
        if proc.returncode != 1 or "--order-by" not in proc.stdout:
            bad.append("非目录任务 rc=%s" % proc.returncode)
        proc = run_client(["--host", "127.0.0.1", "--order-desc", "--pull", "a=b"])
        if proc.returncode != 1 or "--order-desc" not in proc.stdout:
            bad.append("--order-desc 非目录任务 rc=%s" % proc.returncode)
        helped = run_client(["--help"])
        if "--order-by" not in helped.stdout or "--order-desc" not in helped.stdout:
            bad.append("--help 缺少排序参数")
        record("C1 --order-by/--order-desc 参数校验与帮助", not bad, ";".join(bad))

        port = free_port()
        server = start_listener(port, store, ("--max-inbound", "8", "--max-outbound", "8",
                                              "--limit-rate-task", "400000"))
        servers.append(server)
        host_args = ["--host", "127.0.0.1", "--port", str(port),
                     "--store-dir", os.path.join(base, "client-store")]

        # ---------- C2 默认顺序：按相对路径升序 ----------
        src2 = os.path.join(base, "src2")
        for name in ("a.txt", "b.txt", "c.txt"):
            write_file(os.path.join(src2, name), name.encode() * 64)
        proc = run_client([*host_args, "--send-dir", src2 + "=ord2"])
        done = dir_done_of(proc.stdout)
        order2 = basenames_in_order(proc.stdout, "push")
        name_ok = (proc.returncode == 0 and done is not None
                   and done["files"] == 3 and done["failed"] == 0
                   and order2 == ["a.txt", "b.txt", "c.txt"])
        record("C2 默认按 name 升序传输", name_ok,
               "rc=%s order=%s" % (proc.returncode, order2))

        # ---------- C3 size 升序 ----------
        src3 = os.path.join(base, "src3")
        write_file(os.path.join(src3, "a.bin"), b"A" * (300 * 1024))
        write_file(os.path.join(src3, "b.bin"), b"B" * (100 * 1024))
        write_file(os.path.join(src3, "c.bin"), b"C" * (200 * 1024))
        proc = run_client([*host_args, "--order-by", "size", "--send-dir", src3 + "=ord3"])
        done = dir_done_of(proc.stdout)
        order3 = basenames_in_order(proc.stdout, "push")
        size_ok = (proc.returncode == 0 and done is not None and done["files"] == 3
                   and order3 == ["b.bin", "c.bin", "a.bin"]
                   and all(os.path.exists(os.path.join(store, "ord3", name))
                           for name in ("a.bin", "b.bin", "c.bin")))
        record("C3 --order-by size 升序", size_ok,
               "rc=%s order=%s" % (proc.returncode, order3))

        # ---------- C4 size 降序 ----------
        proc = run_client([*host_args, "--order-by", "size", "--order-desc",
                           "--send-dir", src3 + "=ord4"])
        done = dir_done_of(proc.stdout)
        order4 = basenames_in_order(proc.stdout, "push")
        desc_ok = (proc.returncode == 0 and done is not None and done["files"] == 3
                   and order4 == ["a.bin", "c.bin", "b.bin"])
        record("C4 --order-by size --order-desc 降序", desc_ok,
               "rc=%s order=%s" % (proc.returncode, order4))

        # ---------- C5 mtime 升序/降序 ----------
        src5 = os.path.join(base, "src5")
        now = time.time()
        write_file(os.path.join(src5, "old.bin"), b"O" * 1024, now - 3000)
        write_file(os.path.join(src5, "mid.bin"), b"M" * 1024, now - 2000)
        write_file(os.path.join(src5, "new.bin"), b"N" * 1024, now - 1000)
        proc = run_client([*host_args, "--order-by", "mtime", "--send-dir", src5 + "=ord5a"])
        done = dir_done_of(proc.stdout)
        order5a = basenames_in_order(proc.stdout, "push")
        proc_desc = run_client([*host_args, "--order-by", "mtime", "--order-desc",
                                "--send-dir", src5 + "=ord5b"])
        done_desc = dir_done_of(proc_desc.stdout)
        order5b = basenames_in_order(proc_desc.stdout, "push")
        mtime_ok = (proc.returncode == 0 and done is not None
                    and order5a == ["old.bin", "mid.bin", "new.bin"]
                    and proc_desc.returncode == 0 and done_desc is not None
                    and order5b == ["new.bin", "mid.bin", "old.bin"])
        record("C5 --order-by mtime 升序与降序", mtime_ok,
               "asc=%s desc=%s" % (order5a, order5b))

        # ---------- C6 统一预算：max-outbound=2 时窗口退化为 1 ----------
        src6 = os.path.join(base, "src6")
        for index in range(4):
            write_file(os.path.join(src6, "p%d.bin" % (index + 1)), b"P" * (800 * 1024))
        offset = log_offset(log_path)
        proc = run_client([*host_args, "--max-outbound", "2", "--dir-parallel", "8",
                           "--send-dir", src6 + "=budget6"])
        done = dir_done_of(proc.stdout)
        pushes = session_intervals(log_slice(log_path, offset), "push")
        peak6 = max_concurrency(pushes)
        budget_ok = (proc.returncode == 0 and done is not None
                     and done["files"] == 4 and done["ok"] == 4
                     and len(pushes) == 4 and peak6 == 1)
        record("C6 统一预算：--max-outbound 2 时目录并发退化为顺序", budget_ok,
               "rc=%s dir=%s sessions=%d peak=%d" %
               (proc.returncode, done, len(pushes), peak6))

        # ---------- C7 统一预算：并发窗口 = max-outbound - 1 ----------
        src7 = os.path.join(base, "src7")
        for index in range(8):
            write_file(os.path.join(src7, "q%d.bin" % (index + 1)), b"Q" * (800 * 1024))
        offset = log_offset(log_path)
        proc = run_client([*host_args, "--max-outbound", "4", "--dir-parallel", "8",
                           "--send-dir", src7 + "=budget7"])
        done = dir_done_of(proc.stdout)
        pushes = session_intervals(log_slice(log_path, offset), "push")
        peak7 = max_concurrency(pushes)
        window_ok = (proc.returncode == 0 and done is not None
                     and done["files"] == 8 and done["ok"] == 8
                     and len(pushes) == 8 and 2 <= peak7 <= 3)
        record("C7 统一预算：并发窗口不超过 max-outbound-1", window_ok,
               "rc=%s dir=%s sessions=%d peak=%d" %
               (proc.returncode, done, len(pushes), peak7))

        # ---------- C8 pull-dir 按 size 升序 ----------
        remote8 = os.path.join(store, "ord8")
        write_file(os.path.join(remote8, "r1.bin"), b"1" * (300 * 1024))
        write_file(os.path.join(remote8, "r2.bin"), b"2" * (100 * 1024))
        write_file(os.path.join(remote8, "r3.bin"), b"3" * (200 * 1024))
        local8 = os.path.join(base, "local8")
        proc = run_client([*host_args, "--order-by", "size", "--pull-dir", "ord8=" + local8])
        done = dir_done_of(proc.stdout)
        order8 = basenames_in_order(proc.stdout, "pull")
        pull_size_ok = (proc.returncode == 0 and done is not None
                        and done["files"] == 3 and done["ok"] == 3
                        and order8 == ["r2.bin", "r3.bin", "r1.bin"]
                        and read_file(os.path.join(local8, "r1.bin"))
                        == read_file(os.path.join(remote8, "r1.bin")))
        record("C8 pull-dir --order-by size 升序", pull_size_ok,
               "rc=%s order=%s" % (proc.returncode, order8))

        # ---------- C9 pull-dir 按 mtime 降序 ----------
        remote9 = os.path.join(store, "ord9")
        now = time.time()
        write_file(os.path.join(remote9, "o.bin"), b"O" * 1024, now - 3000)
        write_file(os.path.join(remote9, "m.bin"), b"M" * 1024, now - 2000)
        write_file(os.path.join(remote9, "n.bin"), b"N" * 1024, now - 1000)
        local9 = os.path.join(base, "local9")
        proc = run_client([*host_args, "--order-by", "mtime", "--order-desc",
                           "--pull-dir", "ord9=" + local9])
        done = dir_done_of(proc.stdout)
        order9 = basenames_in_order(proc.stdout, "pull")
        pull_mtime_ok = (proc.returncode == 0 and done is not None
                         and done["files"] == 3 and done["ok"] == 3
                         and order9 == ["n.bin", "m.bin", "o.bin"]
                         and all(read_file(os.path.join(local9, name))
                                 == read_file(os.path.join(remote9, name))
                                 for name in ("o.bin", "m.bin", "n.bin")))
        record("C9 pull-dir --order-by mtime 降序", pull_mtime_ok,
               "rc=%s order=%s" % (proc.returncode, order9))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP20 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
