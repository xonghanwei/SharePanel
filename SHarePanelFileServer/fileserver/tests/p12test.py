#!/usr/bin/env python3
"""P12 端到端验收：日志轮转（--log-max-size / --log-max-files）与 JSON 字段裁剪（--log-fields）。

覆盖：参数校验、按行轮转与保留份数、重启后按既有大小轮转、JSON 字段白名单、
      白名单不影响普通日志、NDJSON 跨文件完整性、中文路径轮转、默认不轮转回归。

只依赖 Python 标准库。运行：python fileserver/tests/p12test.py
"""

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SERVER_EXE = os.path.join(ROOT, "bin", "FileServer.exe")

results = []


def record(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS " if ok else "FAIL ") + name + (("  -> " + detail) if detail else ""))


def pattern(size, seed=0):
    unit = bytes((i * 31 + seed) & 0xFF for i in range(256))
    return (unit * (size // len(unit) + 1))[:size]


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
    log = open(store.rstrip("\\/") + ".log", "w", encoding="utf-8", errors="replace")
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
        with open(store.rstrip("\\/") + ".log", "r", encoding="utf-8", errors="replace") as handle:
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


def make_dir(root, count, size=512):
    os.makedirs(root, exist_ok=True)
    for index in range(count):
        with open(os.path.join(root, "f%02d.bin" % index), "wb") as handle:
            handle.write(pattern(size, index))
    return root


def parse_json_lines(text):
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


def all_text_lines(path):
    if not os.path.exists(path):
        return None
    lines = read_text(path).splitlines()
    return [line for line in lines if line.strip()]


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p12-")
    servers = []

    try:
        # ---------- C1 参数校验 ----------
        checks = [
            (["--log-file", os.path.join(base, "c1.log"), "--log-max-size", "abc"], "log-max-size"),
            (["--log-file", os.path.join(base, "c1.log"), "--log-max-files", "0"], "log-max-files"),
            (["--log-max-size", "1024"], "log-file"),
            (["--log-fields", "file"], "log-json"),
            (["--log-json", "--log-fields", "a b"], "log-fields"),
        ]
        bad = []
        for args, keyword in checks:
            proc = run_client(args)
            if proc.returncode != 1 or keyword not in proc.stdout:
                bad.append("%s rc=%s" % (args[0], proc.returncode))
        record("C1 轮转/白名单参数校验", not bad, ";".join(bad))

        small = write_file(os.path.join(base, "small.bin"), pattern(64 * 1024, 5))

        # ---------- C2 按行轮转与保留份数 ----------
        store2 = os.path.join(base, "s2")
        os.makedirs(store2, exist_ok=True)
        port2 = free_port()
        server2 = start_listener(port2, store2)
        servers.append(server2)
        src2 = make_dir(os.path.join(base, "dir2"), 12)
        log2 = os.path.join(base, "rot2.log")
        client2 = run_client(["--host", "127.0.0.1", "--port", str(port2),
                              "--store-dir", os.path.join(base, "client2"),
                              "--log-file", log2, "--log-max-size", "1200", "--log-max-files", "3",
                              "--send-dir", src2 + "=d2"])
        parts2 = [log2, log2 + ".1", log2 + ".2"]
        sizes2 = [os.path.getsize(p) if os.path.exists(p) else -1 for p in parts2]
        lines2_ok = all(
            all(line.startswith("[") for line in (all_text_lines(p) or []))
            for p in parts2 if os.path.exists(p))
        ok = (client2.returncode == 0
              and all(size >= 0 for size in sizes2)
              and not os.path.exists(log2 + ".3")
              and all(0 < size <= 1200 for size in sizes2)
              and lines2_ok)
        record("C2 按行轮转且保留 3 份", ok,
               "rc=%s sizes=%s" % (client2.returncode, sizes2))

        # ---------- C3 保留份数=1 丢弃旧内容 ----------
        store3 = os.path.join(base, "s3")
        os.makedirs(store3, exist_ok=True)
        port3 = free_port()
        server3 = start_listener(port3, store3)
        servers.append(server3)
        log3 = os.path.join(base, "rot3.log")
        client3 = run_client(["--host", "127.0.0.1", "--port", str(port3),
                              "--store-dir", os.path.join(base, "client3"),
                              "--log-file", log3, "--log-max-size", "600", "--log-max-files", "1",
                              "--send-dir", src2 + "=d3"])
        text3 = read_text(log3)
        ok = (client3.returncode == 0
              and os.path.exists(log3) and not os.path.exists(log3 + ".1")
              and os.path.getsize(log3) <= 600
              and "启动：监听" not in text3 and "文件索引：" not in text3
              and len([line for line in text3.splitlines() if line.strip()]) > 0)
        record("C3 --log-max-files 1 只保留最新内容", ok,
               "rc=%s size=%s" % (client3.returncode,
                                  os.path.getsize(log3) if os.path.exists(log3) else -1))

        # ---------- C4 重启后按既有大小立即轮转 ----------
        store4 = os.path.join(base, "s4")
        os.makedirs(store4, exist_ok=True)
        port4 = free_port()
        server4 = start_listener(port4, store4)
        servers.append(server4)
        log4 = os.path.join(base, "rot4.log")
        padding = b"PADDING-MARK\n" * 8000  # 约 104 KB
        with open(log4, "wb") as handle:
            handle.write(padding)
        client4 = run_client(["--host", "127.0.0.1", "--port", str(port4),
                              "--store-dir", os.path.join(base, "client4"),
                              "--log-file", log4, "--log-max-size", "100000", "--log-max-files", "2",
                              "--send", small + "=c4.bin"])
        text4 = read_text(log4)
        ok = (client4.returncode == 0
              and os.path.exists(log4 + ".1")
              and "PADDING-MARK" in read_text(log4 + ".1")
              and "PADDING-MARK" not in text4
              and "[FILE_DONE]" in text4)
        record("C4 启动时既有文件已满则立即轮转", ok, "rc=%s" % client4.returncode)

        # ---------- C5 JSON 字段白名单（服务端 file_done） ----------
        store5 = os.path.join(base, "s5")
        os.makedirs(store5, exist_ok=True)
        port5 = free_port()
        server5 = start_listener(port5, store5, ("--log-json", "--log-fields", "file,status"))
        servers.append(server5)
        push5 = run_client(["--host", "127.0.0.1", "--port", str(port5),
                            "--store-dir", os.path.join(base, "client5"),
                            "--send", small + "=fields.bin"])
        objects5 = parse_json_lines(read_log(store5))
        event5 = find_event(objects5 or [], "file_done")
        keys5 = set(event5.keys()) if event5 else set()
        has_msg5 = any("msg" in obj for obj in (objects5 or []))
        ok = (push5.returncode == 0 and objects5 is not None and event5 is not None
              and keys5 == {"event", "ts", "level", "scope", "file", "status"}
              and event5.get("file") == "fields.bin" and event5.get("status") == "ok"
              and has_msg5)
        record("C5 --log-fields 裁剪事件字段", ok, "keys=%s" % sorted(keys5))

        # ---------- C6 白名单跨事件类型（客户端 dir_done） ----------
        store6 = os.path.join(base, "s6")
        os.makedirs(store6, exist_ok=True)
        port6 = free_port()
        server6 = start_listener(port6, store6)
        servers.append(server6)
        src6 = make_dir(os.path.join(base, "dir6"), 3)
        client6 = run_client(["--host", "127.0.0.1", "--port", str(port6),
                              "--store-dir", os.path.join(base, "client6"),
                              "--log-json", "--log-fields", "op,files",
                              "--send-dir", src6 + "=d6"])
        objects6 = parse_json_lines(client6.stdout)
        dir6 = find_event(objects6 or [], "dir_done")
        keys6 = set(dir6.keys()) if dir6 else set()
        ok = (client6.returncode == 0 and objects6 is not None and dir6 is not None
              and keys6 == {"event", "ts", "level", "scope", "op", "files"}
              and dir6.get("op") == "push-dir" and dir6.get("files") == 3
              and any("msg" in obj for obj in objects6))
        record("C6 白名单对 dir_done 同样生效", ok, "keys=%s" % sorted(keys6))

        # ---------- C7 NDJSON 轮转后每行仍完整 ----------
        store7 = os.path.join(base, "s7")
        os.makedirs(store7, exist_ok=True)
        port7 = free_port()
        server7 = start_listener(port7, store7)
        servers.append(server7)
        src7 = make_dir(os.path.join(base, "dir7"), 10)
        log7 = os.path.join(base, "rot7.ndjson")
        client7 = run_client(["--host", "127.0.0.1", "--port", str(port7),
                              "--store-dir", os.path.join(base, "client7"),
                              "--log-json", "--log-file", log7,
                              "--log-max-size", "3000", "--log-max-files", "4",
                              "--send-dir", src7 + "=d7"])
        objects7 = []
        parsed_ok = True
        for path in [log7, log7 + ".1", log7 + ".2", log7 + ".3"]:
            if not os.path.exists(path):
                continue
            part = parse_json_lines(read_text(path))
            if part is None:
                parsed_ok = False
                break
            objects7.extend(part)
        names7 = {obj.get("file") for obj in objects7
                  if obj.get("event") == "file_done"}
        summary7 = find_event(objects7, "summary")
        ok = (client7.returncode == 0 and parsed_ok
              and len(names7) == 10 and summary7 is not None and summary7.get("exit") == 0
              and os.path.exists(log7 + ".1"))
        record("C7 NDJSON 轮转不产生半行", ok,
               "rc=%s files=%s" % (client7.returncode, len(names7)))

        # ---------- C8 中文日志路径轮转 ----------
        store8 = os.path.join(base, "s8")
        os.makedirs(store8, exist_ok=True)
        port8 = free_port()
        server8 = start_listener(port8, store8)
        servers.append(server8)
        log8 = os.path.join(base, "中文日志.log")
        client8 = run_client(["--host", "127.0.0.1", "--port", str(port8),
                              "--store-dir", os.path.join(base, "client8"),
                              "--log-file", log8, "--log-max-size", "900", "--log-max-files", "2",
                              "--send-dir", src2 + "=d8"])
        ok = (client8.returncode == 0 and os.path.exists(log8)
              and os.path.exists(log8 + ".1") and not os.path.exists(log8 + ".2"))
        record("C8 中文路径按同样规则轮转", ok, "rc=%s" % client8.returncode)

        # ---------- C9 默认不轮转回归 ----------
        store9 = os.path.join(base, "s9")
        os.makedirs(store9, exist_ok=True)
        port9 = free_port()
        server9 = start_listener(port9, store9)
        servers.append(server9)
        log9 = os.path.join(base, "norot.log")
        client9 = run_client(["--host", "127.0.0.1", "--port", str(port9),
                              "--store-dir", os.path.join(base, "client9"),
                              "--log-file", log9,
                              "--send-dir", src2 + "=d9"])
        text9 = read_text(log9)
        ok = (client9.returncode == 0 and not os.path.exists(log9 + ".1")
              and os.path.getsize(log9) > 1200
              and "[DIR_DONE]" in text9
              and all(line.startswith("[") for line in text9.splitlines() if line.strip()))
        record("C9 不传新参数时单文件不轮转", ok,
               "rc=%s size=%s" % (client9.returncode,
                                  os.path.getsize(log9) if os.path.exists(log9) else -1))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP12 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
