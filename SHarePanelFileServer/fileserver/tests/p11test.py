#!/usr/bin/env python3
"""P11 端到端验收：结构化 JSON 日志（--log-json / --log-file）。

覆盖：JSON 控制台事件与字段、JSON+文件落盘（含 summary 事件）、
      纯文本 --log-file、默认文本回归、文件名转义、目录同步 dir_done、
      非法 --log-file 退出码、--verbose --log-json 的 debug 行。

只依赖 Python 标准库。运行：python fileserver/tests/p11test.py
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

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SERVER_EXE = os.path.join(ROOT, "bin", "FileServer.exe")

MIB = 1024 * 1024
SUMMARY_RE = re.compile(
    r"\[SUMMARY\] tasks=(\d+) ok=(\d+) failed=(\d+) skipped=(\d+) bytes=(\d+) "
    r"elapsed=([\d.]+)s exit=(\d+)"
)
FILE_DONE_RE = re.compile(
    r"\[FILE_DONE\] sid=(\S+) op=(\S+) file=(.+) size=(\d+) status=(\S+)"
)

results = []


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


def read_text(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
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


def parse_json_lines(text):
    """全部非空行都必须是 JSON 对象；任意一行失败返回 None。"""
    objects = []
    for line in text.splitlines():
        if not line.strip():
            continue
        try:
            objects.append(json.loads(line))
        except ValueError:
            return None
    return objects


def find_event(objects, name):
    for obj in objects:
        if obj.get("event") == name:
            return obj
    return None


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p11-")
    servers = []

    try:
        # ---------- C1 参数校验 ----------
        p1 = run_client(["--log-file", ""])
        ok = p1.returncode == 1 and "log-file" in p1.stdout
        record("C1 空 --log-file 被拒", ok, "rc=%s" % p1.returncode)

        small = write_file(os.path.join(base, "small.bin"), pattern(64 * 1024, 3))
        small_sha = sha256_file(small)

        # ---------- C2 JSON 控制台事件（服务端接收） ----------
        store2 = os.path.join(base, "s2")
        os.makedirs(store2, exist_ok=True)
        port2 = free_port()
        server2 = start_listener(port2, store2, ("--log-json",))
        servers.append(server2)
        push = run_client(["--host", "127.0.0.1", "--port", str(port2),
                           "--store-dir", os.path.join(base, "client2"),
                           "--send", small + "=small.bin"])
        objects2 = parse_json_lines(read_log(store2))
        event2 = find_event(objects2 or [], "file_done")
        ok = (push.returncode == 0
              and objects2 is not None
              and event2 is not None
              and event2.get("sid")
              and event2.get("op") == "push"
              and event2.get("file") == "small.bin"
              and event2.get("size") == os.path.getsize(small)
              and event2.get("status") == "ok"
              and event2.get("sha256") == small_sha
              and event2.get("level") == "info"
              and event2.get("ts")
              and "[FILE_DONE]" not in read_log(store2))
        record("C2 --log-json 输出事件与字段", ok,
               "rc=%s event=%s" % (push.returncode, "none" if event2 is None else "yes"))

        # ---------- C3 JSON + 文件落盘（客户端） ----------
        store3 = os.path.join(base, "s3")
        os.makedirs(store3, exist_ok=True)
        port3 = free_port()
        server3 = start_listener(port3, store3)
        servers.append(server3)
        log3 = os.path.join(base, "客户端日志3.ndjson")
        client3 = run_client(["--host", "127.0.0.1", "--port", str(port3),
                              "--store-dir", os.path.join(base, "client3"),
                              "--log-json", "--log-file", log3,
                              "--send", small + "=c3.bin"])
        objects3 = parse_json_lines(read_text(log3))
        done3 = find_event(objects3 or [], "file_done")
        summary3 = find_event(objects3 or [], "summary")
        ok = (client3.returncode == 0
              and client3.stdout.strip() == ""
              and objects3 is not None
              and done3 is not None and done3.get("file") == "c3.bin"
              and summary3 is not None and summary3.get("tasks") == 1
              and summary3.get("ok") == 1 and summary3.get("failed") == 0
              and summary3.get("exit") == 0
              and sha256_file(os.path.join(store3, "c3.bin")) == small_sha)
        record("C3 --log-json --log-file 落盘且静默控制台", ok,
               "rc=%s lines=%s" % (client3.returncode,
                                   "bad" if objects3 is None else len(objects3)))

        # ---------- C4 纯文本 --log-file ----------
        store4 = os.path.join(base, "s4")
        os.makedirs(store4, exist_ok=True)
        port4 = free_port()
        server4 = start_listener(port4, store4)
        servers.append(server4)
        log4 = os.path.join(base, "client4.log")
        client4 = run_client(["--host", "127.0.0.1", "--port", str(port4),
                              "--store-dir", os.path.join(base, "client4"),
                              "--log-file", log4,
                              "--send", small + "=c4.bin"])
        text4 = read_text(log4)
        ok = (client4.returncode == 0
              and client4.stdout.strip() == ""
              and "[FILE_DONE]" in text4 and "status=ok" in text4
              and SUMMARY_RE.search(text4) is not None
              and all(line.lstrip().startswith("[") for line in text4.splitlines()
                      if line.strip())
              and sha256_file(os.path.join(store4, "c4.bin")) == small_sha)
        record("C4 纯文本 --log-file 与 summary", ok, "rc=%s" % client4.returncode)

        # ---------- C5 默认文本回归 ----------
        store5 = os.path.join(base, "s5")
        os.makedirs(store5, exist_ok=True)
        port5 = free_port()
        server5 = start_listener(port5, store5)
        servers.append(server5)
        push5 = run_client(["--host", "127.0.0.1", "--port", str(port5),
                            "--store-dir", os.path.join(base, "client5"),
                            "--send", small + "=plain.bin"])
        text5 = read_log(store5)
        match5 = FILE_DONE_RE.search(text5)
        ok = (push5.returncode == 0
              and match5 is not None
              and match5.group(2) == "push" and match5.group(3) == "plain.bin"
              and match5.group(5) == "ok"
              and parse_json_lines(text5) is None)
        record("C5 默认文本日志逐字节兼容", ok, "rc=%s" % push5.returncode)

        # ---------- C6 文件名转义（空格 / 中文 / 特殊符号） ----------
        store6 = os.path.join(base, "s6")
        os.makedirs(store6, exist_ok=True)
        port6 = free_port()
        server6 = start_listener(port6, store6, ("--log-json",))
        servers.append(server6)
        # Windows 文件名禁止 '"' 与 '\\'，这里用其它需要 JSON 转义/编码的字符。
        weird = "weird name 中文 & #1 'q'.txt"
        push6 = run_client(["--host", "127.0.0.1", "--port", str(port6),
                            "--store-dir", os.path.join(base, "client6"),
                            "--send", small + "=" + weird])
        objects6 = parse_json_lines(read_log(store6))
        event6 = find_event(objects6 or [], "file_done")
        ok = (push6.returncode == 0
              and objects6 is not None
              and event6 is not None and event6.get("file") == weird
              and event6.get("status") == "ok"
              and os.path.exists(os.path.join(store6, weird)))
        record("C6 特殊文件名 JSON 正确转义", ok, "rc=%s" % push6.returncode)

        # ---------- C7 目录同步 dir_done ----------
        store7 = os.path.join(base, "s7")
        os.makedirs(store7, exist_ok=True)
        port7 = free_port()
        server7 = start_listener(port7, store7)
        servers.append(server7)
        src_dir = os.path.join(base, "dir7")
        write_file(os.path.join(src_dir, "a.bin"), pattern(1024, 7))
        write_file(os.path.join(src_dir, "sub", "b.bin"), pattern(2048, 8))
        client7 = run_client(["--host", "127.0.0.1", "--port", str(port7),
                              "--store-dir", os.path.join(base, "client7"),
                              "--log-json", "--send-dir", src_dir + "=d7"])
        objects7 = parse_json_lines(client7.stdout)
        dir7 = find_event(objects7 or [], "dir_done")
        ok = (client7.returncode == 0
              and objects7 is not None
              and dir7 is not None
              and dir7.get("op") == "push-dir" and dir7.get("dir") == "d7"
              and dir7.get("files") == 2 and dir7.get("ok") == 2
              and dir7.get("skipped") == 0 and dir7.get("failed") == 0
              and os.path.exists(os.path.join(store7, "d7", "sub", "b.bin")))
        record("C7 --send-dir 产生 dir_done 事件", ok,
               "rc=%s files=%s" % (client7.returncode,
                                   None if dir7 is None else dir7.get("files")))

        # ---------- C8 非法 --log-file 退出码 ----------
        bad_log = os.path.join(base, "no-such-dir", "x.log")
        p8 = run_client(["--host", "127.0.0.1", "--port", str(free_port()),
                         "--store-dir", os.path.join(base, "client8"),
                         "--log-file", bad_log,
                         "--pull", "missing.bin=out.bin"])
        ok = p8.returncode == 1 and "无法打开日志文件" in p8.stdout
        record("C8 非法 --log-file 退出码 1", ok, "rc=%s" % p8.returncode)

        # ---------- C9 --verbose --log-json 的 debug 行 ----------
        store9 = os.path.join(base, "s9")
        os.makedirs(store9, exist_ok=True)
        port9 = free_port()
        server9 = start_listener(port9, store9, ("--log-json", "--verbose"))
        servers.append(server9)
        push9 = run_client(["--host", "127.0.0.1", "--port", str(port9),
                            "--store-dir", os.path.join(base, "client9"),
                            "--send", small + "=v.bin"])
        objects9 = parse_json_lines(read_log(store9))
        has_debug = any(obj.get("level") == "debug" for obj in (objects9 or []))
        ok = (push9.returncode == 0 and objects9 is not None and has_debug
              and sha256_file(os.path.join(store9, "v.bin")) == small_sha)
        record("C9 --verbose --log-json 输出 debug 行", ok, "rc=%s" % push9.returncode)

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP11 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
