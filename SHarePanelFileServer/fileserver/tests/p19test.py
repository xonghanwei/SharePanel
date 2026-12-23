#!/usr/bin/env python3
"""P19 端到端验收：目录任务内并发传输（--dir-parallel）。

覆盖：参数校验与帮助、send-dir/pull-dir 并发传输（服务端会话时间区间重叠即并发证据）、
      默认 1 保持旧的顺序行为、并发下统计（ok/skipped）正确、并发与镜像删除组合、
      并发 + --fail-fast 只启动前若干文件、不带 --fail-fast 时单文件失败不扩散。

只依赖 Python 标准库。运行：python fileserver/tests/p19test.py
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
# [DIR_DONE] 文本格式自 P6 起冻结。
DIR_DONE_RE = re.compile(
    r"\[DIR_DONE\] op=(\S+) files=(\d+) ok=(\d+) skipped=(\d+) failed=(\d+)"
    r"(?: code=(\S+))? dir=(.*)$",
    re.MULTILINE,
)
DIR_DELETED_RE = re.compile(r"\[DIR_DELETED\] op=(\S+) deleted=(\d+) dir=(.*)$", re.MULTILINE)
# 服务端日志：[HH:mm:ss.mmm] [S:xxxxxxxx] 文本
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
    result = {
        "op": match.group(1),
        "files": int(match.group(2)),
        "ok": int(match.group(3)),
        "skipped": int(match.group(4)),
        "failed": int(match.group(5)),
        "code": match.group(6),
        "dir": match.group(7),
        "deleted": 0,
    }
    deleted = DIR_DELETED_RE.search(output)
    if deleted:
        result["deleted"] = int(deleted.group(2))
    return result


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
    """按会话号聚合 [首次出现, 最后出现] 时间区间，仅保留指定 op 的会话。"""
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


def overlap_count(intervals):
    """统计存在时间重叠的会话对数（顺序执行时为 0）。"""
    count = 0
    for i in range(len(intervals)):
        for j in range(i + 1, len(intervals)):
            a, b = intervals[i], intervals[j]
            if a[0] < b[1] and b[0] < a[1]:
                count += 1
    return count


def make_big_files(root, count, size, prefix):
    names = []
    for index in range(count):
        name = "%s%d.bin" % (prefix, index + 1)
        write_file(os.path.join(root, name), bytes([65 + index]) * size)
        names.append(name)
    return names


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p19-")
    store = os.path.join(base, "server")
    os.makedirs(store, exist_ok=True)
    log_path = store.rstrip("\\/") + ".log"
    servers = []

    try:
        # ---------- C1 参数校验与帮助 ----------
        bad = []
        for value in ("0", "17", "abc"):
            proc = run_client(["--host", "127.0.0.1", "--dir-parallel", value,
                               "--send-dir", "a=b"])
            if proc.returncode != 1 or "--dir-parallel" not in proc.stdout:
                bad.append("%s rc=%s" % (value, proc.returncode))
        proc = run_client(["--host", "127.0.0.1", "--dir-parallel", "2",
                           "--send", "a.txt=b.txt"])
        if proc.returncode != 1 or "--dir-parallel" not in proc.stdout:
            bad.append("非目录任务 rc=%s" % proc.returncode)
        helped = run_client(["--help"])
        if "--dir-parallel" not in helped.stdout or "1~16" not in helped.stdout:
            bad.append("--help 缺少 --dir-parallel")
        record("C1 --dir-parallel 参数校验与帮助", not bad, ";".join(bad))

        # 服务端对每条连接限速，保证单个会话持续足够长，便于从时间区间判定并发。
        port = free_port()
        server = start_listener(port, store, ("--max-inbound", "8", "--max-outbound", "4",
                                              "--limit-rate-task", "400000"))
        servers.append(server)
        host_args = ["--host", "127.0.0.1", "--port", str(port),
                     "--store-dir", os.path.join(base, "client-store")]

        # ---------- C2 send-dir 并发推送 ----------
        src2 = os.path.join(base, "src2")
        make_big_files(src2, 4, 800 * 1024, "f")
        write_file(os.path.join(src2, "sub", "deep", "nested.bin"), b"N" * (800 * 1024))
        offset = log_offset(log_path)
        proc = run_client([*host_args, "--dir-parallel", "4", "--send-dir", src2 + "=par2"])
        done = dir_done_of(proc.stdout)
        slice_text = log_slice(log_path, offset)
        pushes = session_intervals(slice_text, "push")
        overlaps = overlap_count(pushes)
        contents_ok = all(
            read_file(os.path.join(store, "par2", name)) == read_file(os.path.join(src2, name))
            for name in ["f1.bin", "f2.bin", "f3.bin", "f4.bin", "sub/deep/nested.bin"])
        parallel_ok = (proc.returncode == 0 and done is not None
                       and done["files"] == 5 and done["ok"] == 5 and done["failed"] == 0
                       and len(pushes) == 5 and overlaps >= 1 and contents_ok)
        record("C2 send-dir 并发推送（会话时间区间重叠）", parallel_ok,
               "rc=%s dir=%s sessions=%d overlaps=%d" %
               (proc.returncode, done, len(pushes), overlaps))

        # ---------- C3 默认 dir-parallel=1 仍为顺序 ----------
        src3 = os.path.join(base, "src3")
        make_big_files(src3, 2, 200 * 1024, "s")
        offset = log_offset(log_path)
        proc = run_client([*host_args, "--send-dir", src3 + "=ser3"])
        done = dir_done_of(proc.stdout)
        pushes = session_intervals(log_slice(log_path, offset), "push")
        seq_ok = (proc.returncode == 0 and done is not None
                  and done["files"] == 2 and done["ok"] == 2
                  and len(pushes) == 2 and overlap_count(pushes) == 0)
        record("C3 未指定 --dir-parallel 时保持顺序传输", seq_ok,
               "rc=%s dir=%s sessions=%d" % (proc.returncode, done, len(pushes)))

        # ---------- C4 pull-dir 并发拉取 ----------
        remote4 = os.path.join(store, "pl4")
        for index in range(4):
            write_file(os.path.join(remote4, "r%d.bin" % (index + 1)),
                       bytes([100 + index]) * (800 * 1024))
        local4 = os.path.join(base, "local4")
        offset = log_offset(log_path)
        proc = run_client([*host_args, "--dir-parallel", "3", "--pull-dir", "pl4=" + local4])
        done = dir_done_of(proc.stdout)
        pulls = session_intervals(log_slice(log_path, offset), "pull")
        pull_ok = (proc.returncode == 0 and done is not None
                   and done["files"] == 4 and done["ok"] == 4 and done["failed"] == 0
                   and len(pulls) == 4 and overlap_count(pulls) >= 1
                   and all(read_file(os.path.join(local4, "r%d.bin" % (i + 1)))
                           == read_file(os.path.join(remote4, "r%d.bin" % (i + 1)))
                           for i in range(4)))
        record("C4 pull-dir 并发拉取（内容一致且会话重叠）", pull_ok,
               "rc=%s dir=%s sessions=%d" % (proc.returncode, done, len(pulls)))

        # ---------- C5 并发下统计：二次拉取全部 skipped ----------
        proc = run_client([*host_args, "--dir-parallel", "4",
                           "--pull-dir", "pl4=" + local4])
        done = dir_done_of(proc.stdout)
        skip_ok = (proc.returncode == 0 and done is not None
                   and done["ok"] == 0 and done["skipped"] == 4 and done["failed"] == 0)
        record("C5 并发拉取二次执行全部 skipped", skip_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C6 并发 + include 过滤的 skipped 统计 ----------
        src6 = os.path.join(base, "src6")
        for name in ("a.txt", "b.txt", "c.txt"):
            write_file(os.path.join(src6, name), name.encode() * 100)
        write_file(os.path.join(src6, "a.bin"), b"B" * 500)
        write_file(os.path.join(src6, "sub", "d.bin"), b"D" * 500)
        proc = run_client([*host_args, "--dir-parallel", "2", "--include", "*.txt",
                           "--send-dir", src6 + "=inc6"])
        done = dir_done_of(proc.stdout)
        include_ok = (proc.returncode == 0 and done is not None
                      and done["files"] == 3 and done["ok"] == 3 and done["skipped"] == 2
                      and done["failed"] == 0
                      and os.path.exists(os.path.join(store, "inc6", "c.txt"))
                      and not os.path.exists(os.path.join(store, "inc6", "a.bin")))
        record("C6 并发 + include 过滤统计", include_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C7 并发 + 镜像删除 ----------
        src7 = os.path.join(base, "src7")
        old7 = time.time() - 3600
        for name in ("m1.bin", "m2.bin", "m3.bin", "m4.bin"):
            write_file(os.path.join(src7, name), name.encode() * 256, old7)
        run_client([*host_args, "--remote-check", "--send-dir", src7 + "=mir7"])
        write_file(os.path.join(store, "mir7", "extra.txt"), b"extra")
        write_file(os.path.join(store, "mir7", "ghost", "deep.txt"), b"ghost")
        # 改动两个文件，确保并发分支被真正使用（两个子任务）。
        write_file(os.path.join(src7, "m1.bin"), b"M1" * 5000, old7)
        write_file(os.path.join(src7, "m2.bin"), b"M2" * 5000, old7)
        proc = run_client([*host_args, "--dir-parallel", "2", "--remote-check", "--delete",
                           "--send-dir", src7 + "=mir7"])
        done = dir_done_of(proc.stdout)
        mirror_ok = (proc.returncode == 0 and done is not None
                     and done["files"] == 2 and done["ok"] == 2 and done["skipped"] == 2
                     and done["deleted"] == 2
                     and not os.path.exists(os.path.join(store, "mir7", "extra.txt"))
                     and not os.path.exists(os.path.join(store, "mir7", "ghost"))
                     and read_file(os.path.join(store, "mir7", "m1.bin")) == b"M1" * 5000)
        record("C7 并发与镜像删除组合", mirror_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C8 并发 + fail-fast：只启动前若干文件 ----------
        bad_dir = os.path.join(store, "ff", "0-bad.txt")
        os.makedirs(bad_dir, exist_ok=True)
        src8 = os.path.join(base, "src8")
        write_file(os.path.join(src8, "0-bad.txt"), b"X" * 100)
        make_big_files(src8, 3, 800 * 1024, "big")
        proc = run_client([*host_args, "--dir-parallel", "2", "--fail-fast",
                           "--retries", "0", "--send-dir", src8 + "=ff"])
        done = dir_done_of(proc.stdout)
        start_ok = (proc.returncode != 0 and done is not None
                    and done["failed"] == 1 and done["files"] < 4
                    and done["code"] is not None
                    and not os.path.exists(os.path.join(store, "ff", "big3.bin")))
        record("C8 并发 + --fail-fast 不再启动后续文件", start_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C9 并发下单文件失败不影响其它 ----------
        bad_dir2 = os.path.join(store, "ff2", "0-bad.txt")
        os.makedirs(bad_dir2, exist_ok=True)
        src9 = os.path.join(base, "src9")
        write_file(os.path.join(src9, "0-bad.txt"), b"Y" * 100)
        make_big_files(src9, 3, 200 * 1024, "ok")
        proc = run_client([*host_args, "--dir-parallel", "3", "--retries", "0",
                           "--send-dir", src9 + "=ff2"])
        done = dir_done_of(proc.stdout)
        isolate_ok = (proc.returncode != 0 and done is not None
                      and done["files"] == 4 and done["ok"] == 3 and done["failed"] == 1
                      and all(read_file(os.path.join(store, "ff2", "ok%d.bin" % i))
                              == read_file(os.path.join(src9, "ok%d.bin" % i))
                              for i in (1, 2, 3)))
        record("C9 并发下单文件失败不扩散", isolate_ok,
               "rc=%s dir=%s" % (proc.returncode, done))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP19 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
