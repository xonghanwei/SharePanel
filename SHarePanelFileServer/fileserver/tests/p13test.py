#!/usr/bin/env python3
"""P13 端到端验收：跨进程文件锁（QLockFile）+ --lock-stale / --no-ipc-lock。

覆盖：参数校验、多实例共享 store-dir 时同目标互斥、不同目标并行、
      持锁进程被杀后可接管、.locks 不进入索引/配额/清单、开关生效、
      中文目标路径、单实例回归与锁文件清理。

只依赖 Python 标准库。运行：python fileserver/tests/p13test.py
"""

import hashlib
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


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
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


def read_text(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


def start_listener(port, store, extra=(), log_path=None):
    if log_path is None:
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


def start_client(args):
    return subprocess.Popen(
        [SERVER_EXE, "--listen-port", "0", *args],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding="utf-8", errors="replace")


def client_output(proc, timeout=180):
    out, _ = proc.communicate(timeout=timeout)
    return out


def write_file(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(data)
    return path


def lock_files(store):
    lock_dir = os.path.join(store, ".locks")
    if not os.path.isdir(lock_dir):
        return []
    return [name for name in os.listdir(lock_dir) if name.endswith(".lock")]


def wait_lock(store, timeout=20.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if lock_files(store):
            return True
        time.sleep(0.05)
    return False


def client_send(port, client_store, spec, extra=()):
    return ["--host", "127.0.0.1", "--port", str(port), "--store-dir", client_store,
            "--send", spec, *extra]


def main():
    if not os.path.exists(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 2

    base = tempfile.mkdtemp(prefix="fs-p13-")
    servers = []

    try:
        # ---------- C1 参数校验 ----------
        checks = [
            (["--lock-stale", "-1"], "lock-stale"),
            (["--lock-stale", "4000"], "lock-stale"),
            (["--lock-stale", "abc"], "lock-stale"),
        ]
        bad = []
        for args, keyword in checks:
            proc = run_client(args)
            if proc.returncode != 1 or keyword not in proc.stdout:
                bad.append("%s=%s rc=%s" % (args[0], args[1], proc.returncode))
        record("C1 --lock-stale 参数校验", not bad, ";".join(bad))

        big = write_file(os.path.join(base, "big.bin"), pattern(8 * 1024 * 1024, 7))
        other = write_file(os.path.join(base, "other.bin"), pattern(8 * 1024 * 1024, 99))
        big_sha = sha256_of(big)

        # ---------- C2 多实例共享 store-dir：同目标互斥 ----------
        store2 = os.path.join(base, "s2")
        os.makedirs(store2, exist_ok=True)
        port2a = free_port()
        port2b = free_port()
        server2a = start_listener(port2a, store2, ("--limit-rate", "2000000"),
                                  os.path.join(base, "s2a.log"))
        server2b = start_listener(port2b, store2, (), os.path.join(base, "s2b.log"))
        servers.extend([server2a, server2b])

        slow2 = start_client(client_send(port2a, os.path.join(base, "c2a"), big + "=shared.bin"))
        has_lock2 = wait_lock(store2)
        conflict2 = run_client(client_send(port2b, os.path.join(base, "c2b"),
                                           other + "=shared.bin", ("--retries", "0")))
        slow2_out = client_output(slow2, timeout=180)
        final2 = os.path.join(store2, "shared.bin")
        ok2 = (has_lock2 and slow2.returncode == 0 and conflict2.returncode == 8
               and "busy_file" in conflict2.stdout
               and os.path.exists(final2) and sha256_of(final2) == big_sha
               and lock_files(store2) == [] and "busy_file" not in slow2_out)
        record("C2 跨实例同目标写入被 busy_file 拒绝", ok2,
               "lock=%s slow_rc=%s fast_rc=%s locks=%s"
               % (has_lock2, slow2.returncode, conflict2.returncode, lock_files(store2)))

        # ---------- C3 不同目标可并行 ----------
        left3 = start_client(client_send(port2a, os.path.join(base, "c3a"),
                                         big + "=par-a.bin", ("--retries", "0")))
        right3 = start_client(client_send(port2b, os.path.join(base, "c3b"),
                                          other + "=par-b.bin", ("--retries", "0")))
        out3a = client_output(left3, timeout=180)
        out3b = client_output(right3, timeout=180)
        file3a = os.path.join(store2, "par-a.bin")
        file3b = os.path.join(store2, "par-b.bin")
        ok3 = (left3.returncode == 0 and right3.returncode == 0
               and sha256_of(file3a) == big_sha
               and sha256_of(file3b) == sha256_of(other))
        record("C3 不同目标并行互不阻塞", ok3,
               "rc=%s/%s" % (left3.returncode, right3.returncode))

        # ---------- C4 持锁进程被杀后可接管 ----------
        slow4 = start_client(client_send(port2a, os.path.join(base, "c4a"),
                                         big + "=stale.bin", ("--retries", "0")))
        has_lock4 = wait_lock(store2)
        stop_process(server2a)
        client_output(slow4, timeout=180)
        # 只验证锁：清掉被杀进程遗留的临时分片，避免续传状态干扰断言。
        for name in os.listdir(store2):
            if name.startswith("stale.bin.part"):
                try:
                    os.remove(os.path.join(store2, name))
                except OSError:
                    pass
        takeover = run_client(client_send(port2b, os.path.join(base, "c4b"),
                                          big + "=stale.bin", ("--retries", "0")))
        final4 = os.path.join(store2, "stale.bin")
        ok4 = (has_lock4 and takeover.returncode == 0
               and os.path.exists(final4) and sha256_of(final4) == big_sha)
        record("C4 持锁进程消失后锁可被接管", ok4,
               "lock=%s rc=%s" % (has_lock4, takeover.returncode))

        # ---------- C5 .locks 不进入索引 / 配额 / 清单 ----------
        store5 = os.path.join(base, "s5")
        write_file(os.path.join(store5, "seed", "a.bin"), pattern(1000, 3))
        write_file(os.path.join(store5, ".locks", "deadbeef.lock"), pattern(500, 5))
        port5 = free_port()
        server5 = start_listener(port5, store5, ("--quota", "10000000"))
        servers.append(server5)
        time.sleep(0.3)
        log5 = read_text(os.path.join(store5 + ".log"))
        local5 = os.path.join(base, "c5")
        pull5 = run_client(["--host", "127.0.0.1", "--port", str(port5),
                            "--store-dir", local5, "--pull-dir", "seed=" + local5])
        got5 = (sorted(name for name in os.listdir(local5) if name != ".locks")
                if os.path.isdir(local5) else [])
        ok5 = (pull5.returncode == 0 and got5 == ["a.bin"]
               and "已收录 1 个文件" in log5 and "当前占用 1000 B" in log5
               and "跨进程文件锁已启用" in log5 and lock_files(local5) == [])
        record("C5 .locks 不进入索引/配额/清单", ok5,
               "rc=%s got=%s" % (pull5.returncode, got5))

        # ---------- C6 --no-ipc-lock 关闭跨进程互斥 ----------
        store6 = os.path.join(base, "s6")
        os.makedirs(store6, exist_ok=True)
        port6a = free_port()
        port6b = free_port()
        server6a = start_listener(port6a, store6, ("--limit-rate", "2000000", "--no-ipc-lock"),
                                  os.path.join(base, "s6a.log"))
        server6b = start_listener(port6b, store6, ("--no-ipc-lock",),
                                  os.path.join(base, "s6b.log"))
        servers.extend([server6a, server6b])

        slow6 = start_client(client_send(port6a, os.path.join(base, "c6a"), big + "=nolo.bin"))
        # 无跨进程锁时不会有 .locks 下的锁文件，用临时分片出现作为「已在写」的信号。
        deadline6 = time.time() + 20.0
        started6 = False
        while time.time() < deadline6:
            if os.path.exists(os.path.join(store6, "nolo.bin.part")):
                started6 = True
                break
            time.sleep(0.05)
        second6 = run_client(client_send(port6b, os.path.join(base, "c6b"),
                                         big + "=nolo.bin", ("--retries", "0")))
        client_output(slow6, timeout=180)
        log6a = read_text(os.path.join(base, "s6a.log"))
        ok6 = (started6 and "busy_file" not in second6.stdout
               and second6.returncode != 8 and "跨进程文件锁已禁用" in log6a
               and lock_files(store6) == [])
        record("C6 --no-ipc-lock 时不再跨进程互斥", ok6,
               "started=%s rc=%s locks=%s" % (started6, second6.returncode, lock_files(store6)))

        # ---------- C7 中文目标路径同样互斥 ----------
        store7 = os.path.join(base, "s7")
        os.makedirs(store7, exist_ok=True)
        port7a = free_port()
        port7b = free_port()
        server7a = start_listener(port7a, store7, ("--limit-rate", "2000000", "--lock-stale", "1"),
                                  os.path.join(base, "s7a.log"))
        server7b = start_listener(port7b, store7, ("--lock-stale", "1",),
                                  os.path.join(base, "s7b.log"))
        servers.extend([server7a, server7b])

        remote7 = "中文 目录/目标 文件.bin"
        slow7 = start_client(client_send(port7a, os.path.join(base, "c7a"), big + "=" + remote7))
        has_lock7 = wait_lock(store7)
        conflict7 = run_client(client_send(port7b, os.path.join(base, "c7b"),
                                           other + "=" + remote7, ("--retries", "0")))
        client_output(slow7, timeout=180)
        final7 = os.path.join(store7, "中文 目录", "目标 文件.bin")
        ok7 = (has_lock7 and conflict7.returncode == 8 and "busy_file" in conflict7.stdout
               and os.path.exists(final7))
        record("C7 中文目标路径同样互斥", ok7,
               "lock=%s rc=%s" % (has_lock7, conflict7.returncode))

        # ---------- C8 单实例回归 + 锁文件清理 ----------
        store8 = os.path.join(base, "s8")
        os.makedirs(store8, exist_ok=True)
        port8 = free_port()
        server8 = start_listener(port8, store8)
        servers.append(server8)
        time.sleep(0.3)
        log8 = read_text(os.path.join(store8 + ".log"))
        push8 = run_client(client_send(port8, os.path.join(base, "c8push"),
                                       big + "=roundtrip.bin"))
        local8 = os.path.join(base, "c8local")
        pull8 = run_client(["--host", "127.0.0.1", "--port", str(port8),
                            "--store-dir", local8,
                            "--pull", "roundtrip.bin=" + os.path.join(local8, "roundtrip.bin")])
        got8 = os.path.join(local8, "roundtrip.bin")
        ok8 = (push8.returncode == 0 and pull8.returncode == 0
               and os.path.exists(got8) and sha256_of(got8) == big_sha
               and "跨进程文件锁已启用" in log8 and lock_files(store8) == [])
        record("C8 单实例传输回归且锁文件已清理", ok8,
               "rc=%s/%s locks=%s" % (push8.returncode, pull8.returncode, lock_files(store8)))

    finally:
        for server in servers:
            stop_process(server)
        shutil.rmtree(base, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("\nP13 %d/%d 通过" % (passed, len(results)))
    if passed != len(results):
        print("失败项：" + "，".join(name for name, ok, _ in results if not ok))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
