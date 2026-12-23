#!/usr/bin/env python3
"""P3 端到端验收：出站任务（--send/--pull/--op）、重试、退出码、并发、与监听并行、v1 互通。

只依赖 Python 标准库。运行：python fileserver/tests/p3test.py
"""

import hashlib
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SERVER_EXE = os.path.join(ROOT, "bin", "FileServer.exe")
LEGACY_EXE = os.path.join(ROOT, "bin", "FileTransferTool.exe")

SUMMARY_RE = re.compile(
    r"\[SUMMARY\] tasks=(\d+) ok=(\d+) failed=(\d+) skipped=(\d+) bytes=(\d+) "
    r"elapsed=([\d.]+)s exit=(\d+)"
)

results = []
LOG_FILES = []


def open_log(path):
    handle = open(path, "w", encoding="utf-8", errors="replace")
    LOG_FILES.append(handle)
    return handle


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


def start_listener(exe, port, store, extra=()):
    # 服务端日志必须写入文件：若留在未读取的管道里，日志会把工作线程写阻塞。
    log_path = store.rstrip("\\/") + ".log"
    log = open_log(log_path)
    proc = subprocess.Popen(
        [exe, "--listen-port", str(port), "--listen-address", "127.0.0.1",
         "--store-dir", store, *extra],
        stdout=log, stderr=subprocess.STDOUT, text=True)
    if not wait_port(port, 15.0):
        stop_process(proc)
        raise RuntimeError("监听端口未就绪：%d" % port)
    return proc


def run_client(args, timeout=120):
    return subprocess.run(
        [SERVER_EXE, "--listen-port", "0", *args],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding="utf-8", errors="replace", timeout=timeout)


def run_legacy(args, timeout=120):
    return subprocess.run(
        [LEGACY_EXE, *args],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding="utf-8", errors="replace", timeout=timeout)


def summary_of(output):
    match = SUMMARY_RE.search(output)
    if not match:
        return None
    keys = ["tasks", "ok", "failed", "skipped", "bytes", "elapsed", "exit"]
    return dict(zip(keys, match.groups()))


def write_file(path, data):
    with open(path, "wb") as handle:
        handle.write(data)


def write_meta(final_path, size, sha256, verified, chunk=65536):
    meta = {
        "v": 2,
        "size": size,
        "sha256": sha256,
        "chunk": chunk,
        "verified": verified,
        "updated": time.strftime("%Y-%m-%dT%H:%M:%S.000"),
    }
    with open(final_path + ".part.meta", "w", encoding="utf-8") as handle:
        json.dump(meta, handle)


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p3-")
    server_store = os.path.join(base, "server")
    client_dir = os.path.join(base, "client")
    os.makedirs(server_store, exist_ok=True)
    os.makedirs(client_dir, exist_ok=True)

    port = free_port()
    server = None
    try:
        server = start_listener(SERVER_EXE, port, server_store,
                                ["--max-inbound", "8", "--max-outbound", "4"])
        host_args = ["--host", "127.0.0.1", "--port", str(port), "--store-dir", client_dir]

        # 1. v2 push
        src1 = os.path.join(client_dir, "push-a.bin")
        data1 = os.urandom(3 * 1024 * 1024 + 123)
        write_file(src1, data1)
        proc = run_client([*host_args, "--send", src1 + "=a.bin"])
        summary = summary_of(proc.stdout)
        ok = (proc.returncode == 0 and summary is not None and summary["exit"] == "0"
              and summary["tasks"] == "1" and summary["ok"] == "1"
              and os.path.exists(os.path.join(server_store, "a.bin"))
              and sha256_file(os.path.join(server_store, "a.bin")) == hashlib.sha256(data1).hexdigest())
        record("v2 push --send", ok, "rc=%s summary=%s" % (proc.returncode, summary))

        # 2. v2 pull
        data2 = os.urandom(2 * 1024 * 1024 + 7)
        write_file(os.path.join(server_store, "b.bin"), data2)
        local2 = os.path.join(client_dir, "pulled-b.bin")
        proc = run_client([*host_args, "--pull", "b.bin=" + local2])
        summary = summary_of(proc.stdout)
        ok = (proc.returncode == 0 and summary is not None and summary["ok"] == "1"
              and os.path.exists(local2)
              and sha256_file(local2) == hashlib.sha256(data2).hexdigest()
              and not os.path.exists(local2 + ".part"))
        record("v2 pull --pull", ok, "rc=%s summary=%s" % (proc.returncode, summary))

        # 3. --op send 兼容模式
        src3 = os.path.join(client_dir, "op-send.bin")
        data3 = os.urandom(512 * 1024)
        write_file(src3, data3)
        proc = run_client([*host_args, "--op", "send", "--source", src3, "--dest", "op-send.bin"])
        ok = (proc.returncode == 0
              and os.path.exists(os.path.join(server_store, "op-send.bin"))
              and sha256_file(os.path.join(server_store, "op-send.bin")) == hashlib.sha256(data3).hexdigest())
        record("--op send", ok, "rc=%s" % proc.returncode)

        # 4. --op pull 兼容模式
        data4 = os.urandom(700 * 1024)
        write_file(os.path.join(server_store, "op-pull.bin"), data4)
        local4 = os.path.join(client_dir, "op-pull-out.bin")
        proc = run_client([*host_args, "--op", "pull", "--remote", "op-pull.bin", "--dest", local4])
        ok = (proc.returncode == 0 and os.path.exists(local4)
              and sha256_file(local4) == hashlib.sha256(data4).hexdigest())
        record("--op pull", ok, "rc=%s" % proc.returncode)

        # 5. 幂等重复推送 -> skipped
        proc = run_client([*host_args, "--send", src1 + "=a.bin"])
        summary = summary_of(proc.stdout)
        ok = (proc.returncode == 0 and summary is not None
              and summary["skipped"] == "1" and summary["ok"] == "0")
        record("重复推送 skipped", ok, "rc=%s summary=%s" % (proc.returncode, summary))

        # 6. 同名不同内容且无 --overwrite -> exists，退出码 3
        src6 = os.path.join(client_dir, "conflict.bin")
        write_file(src6, os.urandom(4096))
        proc = run_client([*host_args, "--send", src6 + "=a.bin"])
        summary = summary_of(proc.stdout)
        ok = (proc.returncode == 3 and "exists" in proc.stdout)
        record("冲突 exists 退出码 3", ok, "rc=%s summary=%s" % (proc.returncode, summary))

        # 7. 远端不存在 -> not_found，退出码 3
        proc = run_client([*host_args, "--pull", "missing.bin=" + os.path.join(client_dir, "x.bin")])
        ok = (proc.returncode == 3 and "not_found" in proc.stdout)
        record("not_found 退出码 3", ok, "rc=%s" % proc.returncode)

        # 8. 启动扫描索引命中：本地已有同名文件，直接跳过拉取且不改写本地内容
        data8 = os.urandom(1024 * 1024)
        write_file(os.path.join(server_store, "indexed.bin"), data8)
        local8 = os.path.join(client_dir, "indexed.bin")
        write_file(local8, b"stale-local-content")
        proc = run_client([*host_args, "--pull", "indexed.bin=" + local8])
        summary = summary_of(proc.stdout)
        ok = (proc.returncode == 0 and summary is not None
              and summary["skipped"] == "1" and summary["ok"] == "0"
              and "文件索引命中" in proc.stdout
              and open(local8, "rb").read() == b"stale-local-content")
        record("启动索引命中跳过拉取", ok, "rc=%s summary=%s" % (proc.returncode, summary))

        # 9. 本地文件不存在时不命中索引，正常拉取
        os.remove(local8)
        proc = run_client([*host_args, "--pull", "indexed.bin=" + local8])
        ok = (proc.returncode == 0 and os.path.exists(local8)
              and sha256_file(local8) == hashlib.sha256(data8).hexdigest())
        record("索引失效后正常拉取", ok, "rc=%s" % proc.returncode)

        # 10. --overwrite 显式要求覆盖时绕过索引
        write_file(local8, b"another-stale-content")
        proc = run_client([*host_args, "--overwrite", "--pull", "indexed.bin=" + local8])
        ok = (proc.returncode == 0
              and sha256_file(local8) == hashlib.sha256(data8).hexdigest())
        record("--overwrite 绕过文件索引", ok, "rc=%s" % proc.returncode)

        # 8. 重复本地目标在提交前被拒绝，退出码 1
        proc = run_client([*host_args, "--pull", "a.bin=" + os.path.join(client_dir, "dup.bin"),
                           "--pull", "b.bin=" + os.path.join(client_dir, "dup.bin")])
        ok = proc.returncode == 1 and "重复的本地目标" in proc.stdout
        record("重复本地目标拒绝", ok, "rc=%s" % proc.returncode)

        # 9. 并发 4 个推送任务
        specs = []
        expected = {}
        for index in range(4):
            payload = os.urandom(1024 * 1024 + index)
            path = os.path.join(client_dir, "multi-%d.bin" % index)
            write_file(path, payload)
            expected["multi-%d.bin" % index] = hashlib.sha256(payload).hexdigest()
            specs.extend(["--send", path + "=multi-%d.bin" % index])
        proc = run_client([*host_args, "--max-outbound", "4", *specs])
        summary = summary_of(proc.stdout)
        ok = (proc.returncode == 0 and summary is not None and summary["ok"] == "4")
        for name, digest in expected.items():
            target = os.path.join(server_store, name)
            ok = ok and os.path.exists(target) and sha256_file(target) == digest
        record("并发 4 个推送", ok, "rc=%s summary=%s" % (proc.returncode, summary))

        # 9b. 推送续传：服务端已有 1 MiB 的 .part 与一致的 meta
        resume_data = os.urandom(2 * 1024 * 1024)
        resume_sha = hashlib.sha256(resume_data).hexdigest()
        resume_src = os.path.join(client_dir, "resume-push.bin")
        write_file(resume_src, resume_data)
        push_target = os.path.join(server_store, "resume-push.bin")
        write_file(push_target + ".part", resume_data[: 1024 * 1024])
        write_meta(push_target, len(resume_data), resume_sha, 1024 * 1024)
        proc = run_client([*host_args, "--send", resume_src + "=resume-push.bin"])
        ok = (proc.returncode == 0
              and os.path.exists(push_target)
              and sha256_file(push_target) == resume_sha
              and "续传决策：offset=1048576" in proc.stdout
              and not os.path.exists(push_target + ".part"))
        record("推送续传（服务端 .part）", ok, "rc=%s" % proc.returncode)

        # 9c. 拉取续传：本地已有 1 MiB 的 .part 与一致的 meta
        pull_data = os.urandom(2 * 1024 * 1024 + 3)
        pull_sha = hashlib.sha256(pull_data).hexdigest()
        write_file(os.path.join(server_store, "resume-pull.bin"), pull_data)
        pull_local = os.path.join(client_dir, "resume-pull-local.bin")
        write_file(pull_local + ".part", pull_data[: 1024 * 1024])
        write_meta(pull_local, len(pull_data), pull_sha, 1024 * 1024)
        proc = run_client([*host_args, "--pull", "resume-pull.bin=" + pull_local])
        ok = (proc.returncode == 0
              and os.path.exists(pull_local)
              and sha256_file(pull_local) == pull_sha
              and "续传决策：offset=1048576" in proc.stdout
              and not os.path.exists(pull_local + ".part"))
        record("拉取续传（本地 .part）", ok, "rc=%s" % proc.returncode)

        # 10. --fail-fast：首个任务失败后不再启动排队任务
        second_remote = "failfast-second.bin"
        proc = run_client([*host_args, "--max-outbound", "1", "--fail-fast", "--retries", "0",
                           "--send", os.path.join(client_dir, "no-such-file.bin") + "=failfast-first.bin",
                           "--send", src3 + "=" + second_remote])
        summary = summary_of(proc.stdout)
        ok = (proc.returncode != 0 and summary is not None and summary["tasks"] == "2"
              and summary["failed"] == "1"
              and not os.path.exists(os.path.join(server_store, second_remote)))
        record("--fail-fast 停止排队", ok, "rc=%s summary=%s" % (proc.returncode, summary))

        # 11. busy 重试后仍失败 -> 退出码 8
        busy_port = free_port()
        busy_server = start_listener(SERVER_EXE, busy_port, server_store, ["--max-inbound", "1"])
        time.sleep(0.6)  # 等 wait_port 的探测连接退出，确保下面的长连接独占唯一槽位
        stalled = socket.create_connection(("127.0.0.1", busy_port), timeout=5)
        try:
            time.sleep(0.4)  # 让服务端占住唯一的入站槽位
            proc = run_client(["--host", "127.0.0.1", "--port", str(busy_port),
                               "--store-dir", client_dir, "--retries", "1",
                               "--send", src1 + "=busy.bin"])
            ok = proc.returncode == 8 and "busy" in proc.stdout
            record("busy 重试后退出码 8", ok, "rc=%s" % proc.returncode)
        finally:
            stalled.close()
            stop_process(busy_server)

        # 12. 监听与出站并行：出站任务在重试等待期间仍能接收入站推送
        para_port = free_port()
        para_store = os.path.join(base, "parallel")
        os.makedirs(para_store, exist_ok=True)
        dead_port = free_port()  # 无监听端口的连接会被拒绝并触发重试退避
        para = subprocess.Popen(
            [SERVER_EXE, "--listen-port", str(para_port), "--listen-address", "127.0.0.1",
             "--store-dir", para_store, "--host", "127.0.0.1", "--port", str(dead_port),
             "--retries", "2", "--send", src3 + "=never.bin"],
            stdout=open_log(para_store + ".log"), stderr=subprocess.STDOUT, text=True)
        try:
            wait_ok = wait_port(para_port, 15.0)
            inbound_src = os.path.join(client_dir, "para-in.bin")
            write_file(inbound_src, os.urandom(256 * 1024))
            proc = run_client(["--host", "127.0.0.1", "--port", str(para_port),
                               "--store-dir", client_dir, "--send", inbound_src + "=para-in.bin"])
            ok = (wait_ok and proc.returncode == 0
                  and os.path.exists(os.path.join(para_store, "para-in.bin")))
            record("监听与出站并行", ok, "rc=%s" % proc.returncode)

            # 出站任务在后台重试并最终失败；因为仍在监听，进程按设计继续常驻。
            out = ""
            deadline = time.time() + 30
            while time.time() < deadline:
                with open(para_store + ".log", "r", encoding="utf-8", errors="replace") as handle:
                    out = handle.read()
                if "network" in out:
                    break
                time.sleep(0.2)
            ok = para.poll() is None and "network" in out and "重试" in out
            record("出站失败后仍继续监听", ok, "alive=%s" % (para.poll() is None))
        finally:
            stop_process(para)

        # 12b. Ctrl+Break 中断出站任务：仍输出 [SUMMARY]，退出码 7
        if os.name == "nt":
            silent = socket.socket()
            silent.bind(("127.0.0.1", 0))
            silent.listen(1)
            silent_port = silent.getsockname()[1]
            held = []

            def hold_connection():
                try:
                    conn, _ = silent.accept()
                    held.append(conn)
                except OSError:
                    pass

            threading.Thread(target=hold_connection, daemon=True).start()
            int_log = os.path.join(base, "interrupt.log")
            intr = subprocess.Popen(
                [SERVER_EXE, "--listen-port", "0", "--host", "127.0.0.1",
                 "--port", str(silent_port), "--store-dir", client_dir,
                 "--retries", "0", "--send", src3 + "=interrupted.bin"],
                stdout=open_log(int_log), stderr=subprocess.STDOUT, text=True,
                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
            time.sleep(1.5)
            intr.send_signal(signal.CTRL_BREAK_EVENT)
            rc = intr.wait(timeout=30)
            with open(int_log, "r", encoding="utf-8", errors="replace") as handle:
                text = handle.read()
            ok = rc == 7 and "[SUMMARY]" in text and "tasks=1" in text
            record("Ctrl+Break 中断出站任务", ok, "rc=%s" % rc)
            silent.close()
            for conn in held:
                conn.close()

        # 13. v1 互通：旧客户端 -> 新服务端
        if os.path.exists(LEGACY_EXE):
            v1_src = os.path.join(client_dir, "v1-in.bin")
            v1_data = os.urandom(1024 * 1024 + 5)
            write_file(v1_src, v1_data)
            legacy = run_legacy(["--listen-port", "0", "--store-dir", client_dir,
                                 "--op", "send", "--host", "127.0.0.1", "--port", str(port),
                                 "--source", v1_src, "--dest", "v1-in.bin"])
            ok = (legacy.returncode == 0
                  and os.path.exists(os.path.join(server_store, "v1-in.bin"))
                  and sha256_file(os.path.join(server_store, "v1-in.bin")) == hashlib.sha256(v1_data).hexdigest())
            record("v1 客户端推送", ok, "rc=%s" % legacy.returncode)

            v1_out_data = os.urandom(900 * 1024)
            write_file(os.path.join(server_store, "v1-out.bin"), v1_out_data)
            v1_local = os.path.join(client_dir, "v1-out-local.bin")
            legacy = run_legacy(["--listen-port", "0", "--store-dir", client_dir,
                                 "--op", "pull", "--host", "127.0.0.1", "--port", str(port),
                                 "--remote", "v1-out.bin", "--dest", v1_local])
            ok = (legacy.returncode == 0 and os.path.exists(v1_local)
                  and sha256_file(v1_local) == hashlib.sha256(v1_out_data).hexdigest())
            record("v1 客户端拉取", ok, "rc=%s" % legacy.returncode)

            # 14. v1 互通：新客户端 --proto 1 -> 旧服务端
            legacy_port = free_port()
            legacy_store = os.path.join(base, "legacy")
            os.makedirs(legacy_store, exist_ok=True)
            legacy_server = start_listener(LEGACY_EXE, legacy_port, legacy_store)
            try:
                proto1 = ["--host", "127.0.0.1", "--port", str(legacy_port), "--proto", "1",
                          "--store-dir", client_dir]
                data14 = os.urandom(1500 * 1024)
                src14 = os.path.join(client_dir, "p1-send.bin")
                write_file(src14, data14)
                proc = run_client([*proto1, "--send", src14 + "=p1-send.bin"])
                ok = (proc.returncode == 0
                      and os.path.exists(os.path.join(legacy_store, "p1-send.bin"))
                      and sha256_file(os.path.join(legacy_store, "p1-send.bin")) == hashlib.sha256(data14).hexdigest())
                record("--proto 1 推送旧服务端", ok, "rc=%s" % proc.returncode)

                data15 = os.urandom(1200 * 1024)
                write_file(os.path.join(legacy_store, "p1-pull.bin"), data15)
                local15 = os.path.join(client_dir, "p1-pull-local.bin")
                proc = run_client([*proto1, "--pull", "p1-pull.bin=" + local15])
                ok = (proc.returncode == 0 and os.path.exists(local15)
                      and sha256_file(local15) == hashlib.sha256(data15).hexdigest())
                record("--proto 1 拉取旧服务端", ok, "rc=%s" % proc.returncode)
            finally:
                stop_process(legacy_server)
        else:
            record("v1 互通（缺少 FileTransferTool.exe）", False)
    finally:
        if server is not None:
            stop_process(server)
        for handle in LOG_FILES:
            handle.close()
        shutil.rmtree(base, ignore_errors=True)

    failed = [name for name, ok, _ in results if not ok]
    print("\n%d/%d 通过" % (len(results) - len(failed), len(results)))
    if failed:
        print("失败：" + ", ".join(failed))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
