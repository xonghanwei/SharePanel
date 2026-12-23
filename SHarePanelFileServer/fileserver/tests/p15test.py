#!/usr/bin/env python3
"""P15 端到端验收：目录同步增强。

覆盖：--exclude/--include glob 过滤（send-dir 与 pull-dir）、符号链接默认跳过与
      --follow-links、pull-dir 按 size+mtime 增量判定、--sync-hash 内容判定、
      清单可选字段 mt/sha（不升协议版本）、参数校验与帮助。

只依赖 Python 标准库。运行：python fileserver/tests/p15test.py
"""

import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import uuid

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
    if proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def read_text(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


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


def write_file(path, data):
    parent = os.path.dirname(path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(data)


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


class Conn:
    def __init__(self, port, timeout=60):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.buf = b""

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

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


def list_entries(port, path, with_hash=False):
    conn = Conn(port)
    request = {"t": "req", "v": 2, "id": new_id(), "op": "list", "path": path}
    if with_hash:
        request["sha"] = True
    conn.send_line(request)
    entries = []
    try:
        while True:
            frame = conn.recv_line()
            kind = frame.get("t")
            if kind == "entry":
                entries.append(frame)
            elif kind == "list_end":
                return entries, frame
            elif kind == "beat":
                continue
            else:
                raise RuntimeError("非预期清单帧：%s" % frame)
    finally:
        conn.close()


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p15-")
    store = os.path.join(base, "server")
    os.makedirs(store, exist_ok=True)
    servers = []

    try:
        # ---------- C1 参数校验与帮助 ----------
        bad = []
        cases = [
            (["--exclude", "*.log"], "exclude"),
            (["--include", "*.txt"], "include"),
            (["--sync-hash"], "sync-hash"),
            (["--sync-hash", "--pull", "a=b"], "sync-hash"),
        ]
        for args, keyword in cases:
            proc = run_client(args)
            if proc.returncode != 1 or keyword not in proc.stdout:
                bad.append("%s rc=%s" % (" ".join(args), proc.returncode))
        helped = run_client(["--help"])
        for option in ("--exclude", "--include", "--follow-links", "--sync-hash"):
            if option not in helped.stdout:
                bad.append("--help 缺少 " + option)
        record("C1 目录同步参数校验与帮助", not bad, ";".join(bad))

        port = free_port()
        server = start_listener(port, store, ("--max-inbound", "8", "--max-outbound", "4"))
        servers.append(server)
        host_args = ["--host", "127.0.0.1", "--port", str(port),
                     "--store-dir", os.path.join(base, "client-store")]

        # ---------- C2 send-dir 的 include/exclude ----------
        src2 = os.path.join(base, "src2")
        tree2 = {
            "a.txt": b"aaa",
            "b.log": b"bbb",
            "sub/c.txt": b"ccc",
            "sub/skip.tmp": b"tmp",
            "build/out.bin": b"out",
            "build/deep/x.txt": b"xxx",
        }
        for rel, data in tree2.items():
            write_file(os.path.join(src2, rel), data)

        proc = run_client([*host_args, "--exclude", "*.log", "--exclude", "*.tmp",
                           "--exclude", "build", "--send-dir", src2 + "=c2"])
        done = dir_done_of(proc.stdout)
        remote2 = os.path.join(store, "c2")
        ok = (proc.returncode == 0 and done is not None
              and done["files"] == "2" and done["ok"] == "2" and done["skipped"] == "4"
              and os.path.exists(os.path.join(remote2, "a.txt"))
              and os.path.exists(os.path.join(remote2, "sub", "c.txt"))
              and not os.path.exists(os.path.join(remote2, "b.log"))
              and not os.path.exists(os.path.join(remote2, "sub", "skip.tmp"))
              and not os.path.exists(os.path.join(remote2, "build", "out.bin"))
              and not os.path.exists(os.path.join(remote2, "build", "deep", "x.txt")))
        record("C2 send-dir 按 exclude 过滤（'*' 不跨目录、目录规则含后代）", ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        proc = run_client([*host_args, "--include", "*.txt", "--send-dir", src2 + "=c2b"])
        done = dir_done_of(proc.stdout)
        remote2b = os.path.join(store, "c2b")
        ok = (proc.returncode == 0 and done is not None
              and done["files"] == "3" and done["ok"] == "3" and done["skipped"] == "3"
              and os.path.exists(os.path.join(remote2b, "a.txt"))
              and os.path.exists(os.path.join(remote2b, "sub", "c.txt"))
              and os.path.exists(os.path.join(remote2b, "build", "deep", "x.txt"))
              and not os.path.exists(os.path.join(remote2b, "b.log")))
        record("C3 send-dir 按 include 过滤（无 '/' 规则匹配任意层级文件名）", ok,
               "rc=%s dir=%s" % (proc.returncode, done))

        # ---------- C4 符号链接默认跳过，--follow-links 跟随 ----------
        src4 = os.path.join(base, "src4")
        write_file(os.path.join(src4, "a.txt"), b"linked-content")
        link_path = os.path.join(src4, "link.txt")
        link_ok = False
        try:
            os.symlink("a.txt", link_path)
            link_ok = True
        except (OSError, NotImplementedError):
            link_ok = False
        if not link_ok:
            record("C4 符号链接默认跳过 / --follow-links 跟随", True,
                   "SKIP 当前环境不允许创建符号链接")
        else:
            proc = run_client([*host_args, "--send-dir", src4 + "=link1"])
            remote4a = os.path.join(store, "link1")
            first_ok = (proc.returncode == 0
                        and os.path.exists(os.path.join(remote4a, "a.txt"))
                        and not os.path.exists(os.path.join(remote4a, "link.txt")))
            proc2 = run_client([*host_args, "--follow-links", "--send-dir", src4 + "=link2"])
            remote4b = os.path.join(store, "link2")
            second_ok = (proc2.returncode == 0
                         and os.path.exists(os.path.join(remote4b, "link.txt"))
                         and read_file(os.path.join(remote4b, "link.txt")) == b"linked-content")
            record("C4 符号链接默认跳过 / --follow-links 跟随", first_ok and second_ok,
                   "rc=%s/%s" % (proc.returncode, proc2.returncode))

        # ---------- C5 pull-dir 按 size+mtime 增量 ----------
        seed5 = os.path.join(store, "sync")
        old = time.time() - 3600
        write_file(os.path.join(seed5, "f1.bin"), b"A" * 1000)
        write_file(os.path.join(seed5, "f2.bin"), b"B" * 2000)
        for name in ("f1.bin", "f2.bin"):
            os.utime(os.path.join(seed5, name), (old, old))

        local5 = os.path.join(base, "local5")
        args5 = ["--host", "127.0.0.1", "--port", str(port),
                 "--store-dir", os.path.join(base, "c5store")]
        proc = run_client([*args5, "--pull-dir", "sync=" + local5])
        done = dir_done_of(proc.stdout)
        first_ok = (proc.returncode == 0 and done is not None
                    and done["files"] == "2" and done["ok"] == "2" and done["skipped"] == "0"
                    and read_file(os.path.join(local5, "f1.bin")) == b"A" * 1000)
        mtime_ok = (first_ok
                    and abs(os.stat(os.path.join(local5, "f1.bin")).st_mtime
                            - os.stat(os.path.join(seed5, "f1.bin")).st_mtime) <= 2.0)

        proc = run_client([*args5, "--pull-dir", "sync=" + local5])
        done = dir_done_of(proc.stdout)
        summary = summary_of(proc.stdout)
        second_ok = (proc.returncode == 0 and done is not None
                     and done["files"] == "0" and done["ok"] == "0" and done["skipped"] == "2"
                     and summary is not None and summary["skipped"] == "2")

        changed = b"C" * 1000
        with open(os.path.join(seed5, "f1.bin"), "wb") as handle:
            handle.write(changed)
        future = time.time() + 30
        os.utime(os.path.join(seed5, "f1.bin"), (future, future))
        proc = run_client([*args5, "--pull-dir", "sync=" + local5])
        done = dir_done_of(proc.stdout)
        third_ok = (proc.returncode == 0 and done is not None
                    and done["files"] == "1" and done["ok"] == "1" and done["skipped"] == "1"
                    and read_file(os.path.join(local5, "f1.bin")) == changed)
        record("C5 pull-dir 增量：回写 mtime、未变更跳过、变更重拉",
               first_ok and mtime_ok and second_ok and third_ok,
               "first=%s mtime=%s second=%s third=%s" % (first_ok, mtime_ok, second_ok, third_ok))

        # ---------- C6 --sync-hash 内容判定 ----------
        seed6 = os.path.join(store, "hashdir")
        old6 = time.time() - 7200
        write_file(os.path.join(seed6, "h1.bin"), b"X" * 4096)
        os.utime(os.path.join(seed6, "h1.bin"), (old6, old6))
        local6 = os.path.join(base, "local6")
        args6 = ["--host", "127.0.0.1", "--port", str(port),
                 "--store-dir", os.path.join(base, "c6store")]
        proc = run_client([*args6, "--pull-dir", "hashdir=" + local6])
        first_ok = (proc.returncode == 0
                    and read_file(os.path.join(local6, "h1.bin")) == b"X" * 4096)

        # 同大小、同 mtime、内容不同：size+mtime 会误判为最新。
        with open(os.path.join(seed6, "h1.bin"), "wb") as handle:
            handle.write(b"Y" * 4096)
        os.utime(os.path.join(seed6, "h1.bin"), (old6, old6))

        proc = run_client([*args6, "--pull-dir", "hashdir=" + local6])
        done = dir_done_of(proc.stdout)
        false_positive = (proc.returncode == 0 and done is not None
                          and done["files"] == "0" and done["skipped"] == "1"
                          and read_file(os.path.join(local6, "h1.bin")) == b"X" * 4096)

        proc = run_client([*args6, "--sync-hash", "--pull-dir", "hashdir=" + local6])
        done = dir_done_of(proc.stdout)
        hash_ok = (proc.returncode == 0 and done is not None
                   and done["files"] == "1" and done["ok"] == "1"
                   and read_file(os.path.join(local6, "h1.bin")) == b"Y" * 4096)
        record("C6 --sync-hash 识别同大小同 mtime 的内容变更",
               first_ok and false_positive and hash_ok,
               "first=%s fallback=%s hash=%s" % (first_ok, false_positive, hash_ok))

        # ---------- C7 清单可选字段 mt / sha ----------
        try:
            entries7, end7 = list_entries(port, "sync", with_hash=False)
            meta_ok = (end7.get("t") == "list_end" and len(entries7) == 2
                       and all("mt" in entry for entry in entries7)
                       and all("sha" not in entry for entry in entries7))
        except (OSError, EOFError, RuntimeError) as exc:
            entries7, meta_ok = [], False
            detail7 = str(exc)
        else:
            detail7 = "entries=%d" % len(entries7)

        try:
            entries7h, end7h = list_entries(port, "sync", with_hash=True)
            hashed_ok = (end7h.get("t") == "list_end" and len(entries7h) == 2)
            if hashed_ok:
                for entry in entries7h:
                    target = os.path.join(seed5, entry.get("path", ""))
                    hashed_ok = (hashed_ok and isinstance(entry.get("sha"), str)
                                 and entry.get("sha") == sha256_file(target)
                                 and "mt" in entry)
        except (OSError, EOFError, RuntimeError) as exc:
            hashed_ok = False
            detail7 += " / " + str(exc)
        record("C7 清单携带可选 mt，按需携带 sha（协议版本不变）",
               meta_ok and hashed_ok, detail7)

        # ---------- C8 pull-dir 的 include/exclude ----------
        seed8 = os.path.join(store, "filterdir")
        tree8 = {
            "keep.txt": b"keep",
            "drop.log": b"drop",
            "sub/keep2.txt": b"keep2",
            "sub/drop.tmp": b"drop2",
            "build/out.bin": b"out",
        }
        for rel, data in tree8.items():
            write_file(os.path.join(seed8, rel), data)

        local8 = os.path.join(base, "local8")
        args8 = ["--host", "127.0.0.1", "--port", str(port),
                 "--store-dir", os.path.join(base, "c8store")]
        proc = run_client([*args8, "--exclude", "*.log", "--exclude", "*.tmp",
                           "--exclude", "build", "--pull-dir", "filterdir=" + local8])
        done = dir_done_of(proc.stdout)
        ok8a = (proc.returncode == 0 and done is not None
                and done["files"] == "2" and done["skipped"] == "3"
                and os.path.exists(os.path.join(local8, "keep.txt"))
                and os.path.exists(os.path.join(local8, "sub", "keep2.txt"))
                and not os.path.exists(os.path.join(local8, "drop.log"))
                and not os.path.exists(os.path.join(local8, "sub", "drop.tmp"))
                and not os.path.exists(os.path.join(local8, "build", "out.bin")))

        local8b = os.path.join(base, "local8b")
        proc = run_client([*args8, "--include", "*.txt",
                           "--pull-dir", "filterdir=" + local8b])
        done = dir_done_of(proc.stdout)
        ok8b = (proc.returncode == 0 and done is not None
                and done["files"] == "2" and done["skipped"] == "3"
                and os.path.exists(os.path.join(local8b, "keep.txt"))
                and os.path.exists(os.path.join(local8b, "sub", "keep2.txt"))
                and not os.path.exists(os.path.join(local8b, "drop.log")))
        record("C8 pull-dir 按 include/exclude 过滤清单条目", ok8a and ok8b,
               "exclude=%s include=%s" % (ok8a, ok8b))

        # ---------- C9 服务端清单的符号链接策略 ----------
        seed9 = os.path.join(store, "linkdir")
        write_file(os.path.join(seed9, "real.txt"), b"real")
        server_link_ok = False
        try:
            os.symlink("real.txt", os.path.join(seed9, "alias.txt"))
            server_link_ok = True
        except (OSError, NotImplementedError):
            server_link_ok = False
        if not server_link_ok:
            record("C9 服务端清单默认跳过符号链接，--follow-links 跟随", True,
                   "SKIP 当前环境不允许创建符号链接")
        else:
            local9 = os.path.join(base, "local9")
            args9 = ["--host", "127.0.0.1", "--port", str(port),
                     "--store-dir", os.path.join(base, "c9store")]
            proc = run_client([*args9, "--pull-dir", "linkdir=" + local9])
            default_ok = (proc.returncode == 0
                          and os.path.exists(os.path.join(local9, "real.txt"))
                          and not os.path.exists(os.path.join(local9, "alias.txt")))

            port9 = free_port()
            server9 = start_listener(port9, store, ("--follow-links",))
            servers.append(server9)
            local9b = os.path.join(base, "local9b")
            proc = run_client(["--host", "127.0.0.1", "--port", str(port9),
                               "--store-dir", os.path.join(base, "c9bstore"),
                               "--pull-dir", "linkdir=" + local9b])
            follow_ok = (proc.returncode == 0
                         and os.path.exists(os.path.join(local9b, "alias.txt"))
                         and read_file(os.path.join(local9b, "alias.txt")) == b"real")
            record("C9 服务端清单默认跳过符号链接，--follow-links 跟随",
                   default_ok and follow_ok, "default=%s follow=%s" % (default_ok, follow_ok))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP15 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
