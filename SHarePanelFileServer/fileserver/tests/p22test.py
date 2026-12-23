#!/usr/bin/env python3
"""P22 端到端验收：FTP 客户端单文件上传/下载（--ftp-*）。

覆盖：参数校验与帮助、匿名/账号密码、EPSV 优先与 PASV 回退、REST 断点续传、
      同大小跳过、覆盖保护（exists）、远端不存在（not_found）、登录失败
      （unauthorized）、单任务限速与 [FILE_DONE] 日志契约。

只依赖 Python 标准库；内置一个最小 FTP 测试服务器。
运行：python fileserver/tests/p22test.py
"""

import os
import random
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SERVER_EXE = os.path.join(ROOT, "bin", "FileServer.exe")

FILE_DONE_RE = re.compile(
    r"\[FILE_DONE\] sid=(\S+) op=(\S+) file=(.*?) size=(\d+) status=(\S+)(?: code=(\S+))?$",
    re.MULTILINE,
)

KB = 1024
ONE_MB = 1024 * KB
RATE = 256 * KB
SLOW_MIN = 2.5

results = []


def record(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS " if ok else "FAIL ") + name + (("  -> " + detail) if detail else ""))


def free_port():
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.bind(("127.0.0.1", 0))
    port = sock.getsockname()[1]
    sock.close()
    return port


def write_file(path, data):
    parent = os.path.dirname(path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(data)


def read_file(path):
    with open(path, "rb") as handle:
        return handle.read()


def payload(size, seed=1):
    rng = random.Random(seed)
    return bytes(rng.getrandbits(8) for _ in range(size))


def run_client(args, timeout=300):
    return subprocess.run(
        [SERVER_EXE, "--listen-port", "0", *args],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding="utf-8", errors="replace", timeout=timeout)


def file_done_of(output, op=None):
    for match in FILE_DONE_RE.finditer(output):
        if op is None or match.group(2) == op:
            return {
                "sid": match.group(1),
                "op": match.group(2),
                "file": match.group(3),
                "size": int(match.group(4)),
                "status": match.group(5),
                "code": match.group(6),
            }
    return None


class FtpTestServer(threading.Thread):
    """最小明文 FTP 服务器：只实现 P22 客户端用到的命令。"""

    def __init__(self, root, user="anonymous", password="anonymous", allow_epsv=True):
        super().__init__(daemon=True)
        self.root = os.path.abspath(root)
        self.user = user
        self.password = password
        self.allow_epsv = allow_epsv

        self.commands = []
        self.rest_offsets = []
        self.retr_bytes = {}
        self.stor_bytes = {}
        self.lock = threading.Lock()

        self._listen = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._listen.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._listen.bind(("127.0.0.1", 0))
        self._listen.listen(8)
        self.port = self._listen.getsockname()[1]
        self._stopped = False

    def close(self):
        self._stopped = True
        try:
            self._listen.close()
        except OSError:
            pass

    def command_names(self):
        with self.lock:
            return [name for name, _ in self.commands]

    def run(self):
        while not self._stopped:
            try:
                conn, _ = self._listen.accept()
            except OSError:
                break
            threading.Thread(target=self._handle, args=(conn,), daemon=True).start()

    def _local(self, remote):
        rel = remote.replace("\\", "/").lstrip("/")
        return os.path.join(self.root, *[part for part in rel.split("/") if part])

    def _handle(self, conn):
        conn.settimeout(30)
        stream = conn.makefile("rb")
        passive = None
        rest = 0
        pending_user = ""
        logged = False

        def send(text):
            conn.sendall(text.encode("utf-8"))

        def send_multiline(lines):
            conn.sendall(("\r\n".join(lines) + "\r\n").encode("utf-8"))

        def open_passive():
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.bind(("127.0.0.1", 0))
            sock.listen(1)
            return sock

        try:
            send("220 P22 test FTP ready\r\n")
            while True:
                raw = stream.readline()
                if not raw:
                    break
                text = raw.decode("utf-8", "replace").rstrip("\r\n")
                cmd, _, arg = text.partition(" ")
                cmd = cmd.upper()
                with self.lock:
                    self.commands.append((cmd, arg))

                if cmd == "USER":
                    pending_user = arg
                    send("331 Password required\r\n")
                    continue
                if cmd == "PASS":
                    if pending_user == self.user and arg == self.password:
                        logged = True
                        send("230 Logged in\r\n")
                    else:
                        send("530 Login incorrect\r\n")
                    continue
                if cmd == "QUIT":
                    send("221 Bye\r\n")
                    break
                if not logged:
                    send("530 Please login first\r\n")
                    continue

                if cmd == "SYST":
                    send("215 UNIX Type: L8\r\n")
                elif cmd == "FEAT":
                    send_multiline(["211-Features:", " EPSV", " PASV", " REST STREAM",
                                    " SIZE", " MDTM", "211 End"])
                elif cmd == "TYPE":
                    send("200 Type set\r\n")
                elif cmd == "PWD":
                    send('257 "/" is current directory\r\n')
                elif cmd == "NOOP":
                    send("200 OK\r\n")
                elif cmd == "EPSV":
                    if not self.allow_epsv:
                        send("500 EPSV not understood\r\n")
                        continue
                    if passive:
                        passive.close()
                    passive = open_passive()
                    send("229 Entering Extended Passive Mode (|||%d|)\r\n"
                         % passive.getsockname()[1])
                elif cmd == "PASV":
                    if passive:
                        passive.close()
                    passive = open_passive()
                    port = passive.getsockname()[1]
                    send("227 Entering Passive Mode (127,0,0,1,%d,%d)\r\n"
                         % (port // 256, port % 256))
                elif cmd == "SIZE":
                    local = self._local(arg)
                    if os.path.isfile(local):
                        send("213 %d\r\n" % os.path.getsize(local))
                    else:
                        send("550 No such file\r\n")
                elif cmd == "MDTM":
                    local = self._local(arg)
                    if os.path.isfile(local):
                        send("213 %s\r\n"
                             % time.strftime("%Y%m%d%H%M%S",
                                             time.gmtime(os.path.getmtime(local))))
                    else:
                        send("550 No such file\r\n")
                elif cmd == "REST":
                    try:
                        rest = int(arg)
                        send("350 Restarting at %d\r\n" % rest)
                    except ValueError:
                        send("501 Bad offset\r\n")
                elif cmd == "RETR":
                    local = self._local(arg)
                    if passive is None:
                        send("425 Use PASV first\r\n")
                        continue
                    if not os.path.isfile(local):
                        passive.close()
                        passive = None
                        send("550 No such file\r\n")
                        continue
                    send("150 Opening BINARY mode data connection\r\n")
                    data, _ = passive.accept()
                    passive.close()
                    passive = None
                    total = 0
                    with open(local, "rb") as handle:
                        handle.seek(rest)
                        while True:
                            chunk = handle.read(65536)
                            if not chunk:
                                break
                            data.sendall(chunk)
                            total += len(chunk)
                    data.close()
                    with self.lock:
                        self.rest_offsets.append(rest)
                        self.retr_bytes[arg] = self.retr_bytes.get(arg, 0) + total
                    rest = 0
                    send("226 Transfer complete\r\n")
                elif cmd == "STOR":
                    local = self._local(arg)
                    if passive is None:
                        send("425 Use PASV first\r\n")
                        continue
                    send("150 Opening BINARY mode data connection\r\n")
                    data, _ = passive.accept()
                    passive.close()
                    passive = None
                    parent = os.path.dirname(local)
                    if parent:
                        os.makedirs(parent, exist_ok=True)
                    mode = "r+b" if (rest > 0 and os.path.isfile(local)) else "wb"
                    total = 0
                    with open(local, mode) as handle:
                        handle.seek(rest)
                        while True:
                            chunk = data.recv(65536)
                            if not chunk:
                                break
                            handle.write(chunk)
                            total += len(chunk)
                        handle.truncate()
                    data.close()
                    with self.lock:
                        self.stor_bytes[arg] = self.stor_bytes.get(arg, 0) + total
                    rest = 0
                    send("226 Transfer complete\r\n")
                else:
                    send("502 Command not implemented\r\n")
        except (OSError, ValueError):
            pass
        finally:
            if passive:
                try:
                    passive.close()
                except OSError:
                    pass
            try:
                stream.close()
                conn.close()
            except OSError:
                pass


def main():
    work = tempfile.mkdtemp(prefix="p22_")
    store = os.path.join(work, "store")
    os.makedirs(store, exist_ok=True)

    src_data = payload(512 * KB, seed=22)
    src = os.path.join(work, "source.bin")
    write_file(src, src_data)

    # ---------- C1 参数校验与帮助 ----------
    proc = run_client(["--store-dir", store, "--ftp-upload", src])
    record("C1a 缺少 --ftp-host 退出码 1", proc.returncode == 1 and "--ftp-host" in proc.stdout,
           "rc=%d" % proc.returncode)

    proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                       "--ftp-port", "0", "--ftp-upload", src])
    record("C1b --ftp-port 越界退出码 1", proc.returncode == 1 and "--ftp-port" in proc.stdout,
           "rc=%d" % proc.returncode)

    proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                       "--ftp-timeout", "0", "--ftp-upload", src])
    record("C1c --ftp-timeout 越界退出码 1", proc.returncode == 1 and "--ftp-timeout" in proc.stdout,
           "rc=%d" % proc.returncode)

    proc = run_client(["--store-dir", store, "--host", "127.0.0.1",
                       "--ftp-upload", src])
    record("C1d FTP 任务不复用 --host", proc.returncode == 1 and "--ftp-host" in proc.stdout,
           "rc=%d" % proc.returncode)

    proc = run_client(["--store-dir", store, "--op", "send", "--source", src,
                       "--ftp-host", "127.0.0.1", "--ftp-upload", src])
    record("C1e --op 与 FTP 任务互斥", proc.returncode == 1 and "不能与" in proc.stdout,
           "rc=%d" % proc.returncode)

    proc = run_client(["--help"])
    record("C1f 帮助包含 --ftp-upload/--ftp-download",
           proc.returncode == 0 and "--ftp-upload" in proc.stdout
           and "--ftp-download" in proc.stdout,
           "rc=%d" % proc.returncode)

    # ---------- C2 匿名上传 + EPSV ----------
    server = FtpTestServer(os.path.join(work, "ftp1"))
    server.start()
    try:
        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-upload", src + "=/up/a.bin"])
        uploaded = server._local("/up/a.bin")
        done = file_done_of(proc.stdout, "ftp-push")
        record("C2 匿名上传成功且内容一致",
               proc.returncode == 0 and os.path.isfile(uploaded)
               and read_file(uploaded) == src_data,
               "rc=%d" % proc.returncode)
        record("C2b [FILE_DONE] op=ftp-push status=ok",
               done is not None and done["status"] == "ok" and done["size"] == len(src_data),
               str(done))
        record("C2c 优先使用 EPSV",
               "EPSV" in server.command_names() and "PASV" not in server.command_names(),
               str(server.command_names()[:8]))
    finally:
        server.close()

    # ---------- C3 账号密码与登录失败 ----------
    server = FtpTestServer(os.path.join(work, "ftp2"), user="alice", password="secret")
    server.start()
    try:
        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-user", "alice", "--ftp-password", "secret",
                           "--ftp-upload", src + "=/alice.bin"])
        record("C3a 账号密码登录并上传成功",
               proc.returncode == 0
               and read_file(server._local("/alice.bin")) == src_data,
               "rc=%d" % proc.returncode)

        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-user", "alice", "--ftp-password", "bad",
                           "--ftp-upload", src + "=/alice-bad.bin"])
        done = file_done_of(proc.stdout, "ftp-push")
        record("C3b 密码错误 code=unauthorized/退出码 3",
               proc.returncode == 3 and done is not None and done["code"] == "unauthorized",
               "rc=%d done=%s" % (proc.returncode, done))
    finally:
        server.close()

    # ---------- C4 下载 ----------
    server = FtpTestServer(os.path.join(work, "ftp3"))
    write_file(server._local("/pub/b.bin"), src_data)
    server.start()
    target = os.path.join(work, "down", "b.bin")
    try:
        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-download", "/pub/b.bin=" + target])
        done = file_done_of(proc.stdout, "ftp-pull")
        record("C4 下载成功且内容一致",
               proc.returncode == 0 and os.path.isfile(target)
               and read_file(target) == src_data,
               "rc=%d" % proc.returncode)
        record("C4b [FILE_DONE] op=ftp-pull status=ok",
               done is not None and done["status"] == "ok" and done["size"] == len(src_data),
               str(done))
    finally:
        server.close()

    # ---------- C5 PASV 回退 ----------
    server = FtpTestServer(os.path.join(work, "ftp4"), allow_epsv=False)
    write_file(server._local("/c.bin"), src_data)
    server.start()
    target = os.path.join(work, "down", "c.bin")
    try:
        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-download", "/c.bin=" + target])
        names = server.command_names()
        record("C5 EPSV 被拒后回退 PASV",
               proc.returncode == 0 and read_file(target) == src_data
               and "EPSV" in names and "PASV" in names,
               "rc=%d cmds=%s" % (proc.returncode, names[:8]))
    finally:
        server.close()

    # ---------- C6 REST 断点续传 ----------
    big = payload(512 * KB, seed=66)
    server = FtpTestServer(os.path.join(work, "ftp5"))
    write_file(server._local("/big.bin"), big)
    server.start()
    target = os.path.join(work, "resume", "big.bin")
    os.makedirs(os.path.dirname(target), exist_ok=True)
    part = target + ".part"
    write_file(part, big[:200 * KB])
    try:
        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-download", "/big.bin=" + target])
        record("C6 .part + REST 只补剩余部分",
               proc.returncode == 0 and read_file(target) == big
               and server.retr_bytes.get("/big.bin") == len(big) - 200 * KB
               and server.rest_offsets == [200 * KB],
               "rc=%d retr=%s rest=%s" % (proc.returncode, server.retr_bytes,
                                          server.rest_offsets))
        record("C6b 续传后 .part 已清理", not os.path.exists(part), part)
    finally:
        server.close()

    # ---------- C7 覆盖保护 / 同大小跳过 ----------
    server = FtpTestServer(os.path.join(work, "ftp6"))
    server.start()
    try:
        remote = "/same.bin"
        write_file(server._local(remote), src_data)
        before = server.stor_bytes.get(remote, 0)
        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-upload", src + "=" + remote])
        done = file_done_of(proc.stdout, "ftp-push")
        record("C7a 远端同大小 -> skipped",
               proc.returncode == 0 and done is not None
               and done["status"] == "skipped"
               and server.stor_bytes.get(remote, 0) == before,
               "rc=%d done=%s" % (proc.returncode, done))

        remote2 = "/diff.bin"
        write_file(server._local(remote2), b"x" * 10)
        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-upload", src + "=" + remote2])
        done = file_done_of(proc.stdout, "ftp-push")
        record("C7b 远端不同大小且未 --overwrite -> exists/退出码 4",
               proc.returncode == 4 and done is not None and done["code"] == "exists",
               "rc=%d done=%s" % (proc.returncode, done))

        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-upload", src + "=" + remote2, "--overwrite"])
        record("C7c --overwrite 覆盖远端成功",
               proc.returncode == 0 and read_file(server._local(remote2)) == src_data,
               "rc=%d" % proc.returncode)

        local_exists = os.path.join(work, "exists", "a.bin")
        write_file(local_exists, b"old")
        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-download", "/same.bin=" + local_exists])
        done = file_done_of(proc.stdout, "ftp-pull")
        record("C7d 本地已存在且未 --overwrite -> exists/退出码 4",
               proc.returncode == 4 and done is not None and done["code"] == "exists",
               "rc=%d done=%s" % (proc.returncode, done))

        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-download", "/same.bin=" + local_exists, "--overwrite"])
        record("C7e 下载 --overwrite 覆盖本地成功",
               proc.returncode == 0 and read_file(local_exists) == src_data,
               "rc=%d" % proc.returncode)
    finally:
        server.close()

    # ---------- C8 远端不存在 ----------
    server = FtpTestServer(os.path.join(work, "ftp7"))
    server.start()
    try:
        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-download", "/missing.bin=" + os.path.join(work, "m.bin")])
        done = file_done_of(proc.stdout, "ftp-pull")
        record("C8 远端不存在 -> not_found/退出码 3",
               proc.returncode == 3 and done is not None and done["code"] == "not_found",
               "rc=%d done=%s" % (proc.returncode, done))
    finally:
        server.close()

    # ---------- C9 单任务限速 ----------
    server = FtpTestServer(os.path.join(work, "ftp8"))
    write_file(server._local("/slow.bin"), payload(ONE_MB, seed=99))
    server.start()
    target = os.path.join(work, "slow", "slow.bin")
    try:
        start = time.time()
        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-download", "/slow.bin=" + target,
                           "--limit-rate-task", str(RATE)])
        elapsed = time.time() - start
        record("C9 --limit-rate-task 对 FTP 下载生效",
               proc.returncode == 0 and read_file(target) == payload(ONE_MB, seed=99)
               and elapsed >= SLOW_MIN,
               "rc=%d elapsed=%.2fs" % (proc.returncode, elapsed))
    finally:
        server.close()

    # ---------- C10 默认远端文件名 ----------
    server = FtpTestServer(os.path.join(work, "ftp9"))
    server.start()
    try:
        proc = run_client(["--store-dir", store,
                           "--ftp-host", "127.0.0.1", "--ftp-port", str(server.port),
                           "--ftp-upload", src])
        record("C10 上传缺省 remote 使用源文件名",
               proc.returncode == 0
               and read_file(server._local("/source.bin")) == src_data,
               "rc=%d" % proc.returncode)
    finally:
        server.close()

    failed = [name for name, ok, _ in results if not ok]
    print("\nP22: %d/%d passed" % (len(results) - len(failed), len(results)))
    if failed:
        print("FAILED: " + ", ".join(failed))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
