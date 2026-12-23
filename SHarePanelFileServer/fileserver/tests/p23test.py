#!/usr/bin/env python3
"""P23 端到端验收：FTP 目录递归同步、上传续传、FTPS、主动模式与批量清单。

覆盖：--ftp-upload-dir/--ftp-download-dir 递归与空目录、--ftp-delete 镜像删除
      （含 --dry-run）、--ftp-upload-list 清单批量、--ftp-upload-resume 断点续传、
      MLSD 不可用时回退 LIST、--ftp-active（PORT）、显式/隐式 FTPS 与参数校验。

只依赖 Python 标准库；内置最小 FTP 测试服务器。FTPS 成功用例需要 openssl
（PATH 中可用时自动启用，否则跳过并打印 SKIP）。
运行：python fileserver/tests/p23test.py
"""

import glob
import os
import random
import re
import shutil
import socket
import ssl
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
DIR_DONE_RE = re.compile(
    r"\[DIR_DONE\] op=(\S+) files=(\d+) ok=(\d+) skipped=(\d+) failed=(\d+)"
    r"(?: code=(\S+))? dir=(.*)$",
    re.MULTILINE,
)
DELETE_PLAN_RE = re.compile(r"\[DELETE_PLAN\] op=(\S+) type=(\S+) path=(.*)$", re.MULTILINE)
DIR_DELETED_RE = re.compile(r"\[DIR_DELETED\] op=(\S+) deleted=(\d+) dir=(.*)$", re.MULTILINE)

KB = 1024
results = []


def record(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS " if ok else "FAIL ") + name + (("  -> " + detail) if detail else ""))


def skip(name, detail=""):
    print("SKIP " + name + (("  -> " + detail) if detail else ""))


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


def run_client(args, timeout=300, extra_path=None):
    env = None
    if extra_path:
        env = dict(os.environ)
        env["PATH"] = extra_path + os.pathsep + env.get("PATH", "")
    return subprocess.run(
        [SERVER_EXE, "--listen-port", "0", *args],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding="utf-8", errors="replace", timeout=timeout, env=env)


def openssl_runtime_dir():
    """返回同时包含 libssl/libcrypto 1.1 的目录；找不到返回 None。

    Qt 5.15 只能加载 OpenSSL 1.1；系统里若由其他软件携带，可用
    P23_OPENSSL_DIR 显式指定，否则从常见目录做有限深度探测。
    """
    candidates = [os.environ.get("P23_OPENSSL_DIR"), os.path.dirname(SERVER_EXE),
                  r"C:\Qt\5.15.2\mingw81_64\bin"]
    candidates += os.environ.get("PATH", "").split(os.pathsep)
    for base in (r"C:\Program Files", r"C:\Program Files (x86)"):
        for depth in (1, 2, 3):
            pattern = os.path.join(base, *(["*"] * depth), "libssl-1_1-x64.dll")
            candidates += glob.glob(pattern)
    for item in candidates:
        if not item:
            continue
        path = item if os.path.isdir(item) else os.path.dirname(item)
        if (os.path.isfile(os.path.join(path, "libssl-1_1-x64.dll"))
                and os.path.isfile(os.path.join(path, "libcrypto-1_1-x64.dll"))):
            return path
    return None


def file_done_of(output, op=None):
    for match in FILE_DONE_RE.finditer(output):
        if op is None or match.group(2) == op:
            return {
                "op": match.group(2),
                "file": match.group(3),
                "size": int(match.group(4)),
                "status": match.group(5),
                "code": match.group(6),
            }
    return None


def dir_done_of(output, op):
    for match in DIR_DONE_RE.finditer(output):
        if match.group(1) == op:
            return {
                "op": match.group(1),
                "files": int(match.group(2)),
                "ok": int(match.group(3)),
                "skipped": int(match.group(4)),
                "failed": int(match.group(5)),
                "code": match.group(6),
                "dir": match.group(7),
            }
    return None


class FtpTestServer(threading.Thread):
    """最小 FTP 服务器：支持 P22 单文件与 P23 目录/TLS/主动模式所需命令。"""

    def __init__(self, root, user="anonymous", password="anonymous", allow_epsv=True,
                 allow_mlsd=True, tls_mode="none", context=None,
                 epsv_429_once=False, passive_refused_once=False):
        super().__init__(daemon=True)
        self.root = os.path.abspath(root)
        self.user = user
        self.password = password
        self.allow_epsv = allow_epsv
        self.allow_mlsd = allow_mlsd
        self.tls_mode = tls_mode  # none / explicit / implicit
        self.context = context
        self.epsv_429_once = epsv_429_once  # 第一次 EPSV 返回 429，第二次正常
        self.passive_refused_once = passive_refused_once  # 第一次 EPSV/PASV 端口立即关闭（数据连接会被拒）

        self.commands = []
        self.rest_offsets = []
        self.retr_bytes = {}
        self.stor_bytes = {}
        self.lock = threading.Lock()
        self._epsv_count = 0   # epsv_429_once: 第一次 EPSV 返回 429
        self._passive_count = 0  # passive_refused_once: 第一次被动端口立即关闭

        self._listen = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._listen.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._listen.bind(("127.0.0.1", 0))
        self._listen.listen(16)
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

    def _resolve(self, cwd, arg):
        if arg.startswith("/"):
            return arg.rstrip("/") or "/"
        base = "" if cwd == "/" else cwd
        return (base + "/" + arg).rstrip("/") or "/"

    def _local(self, remote):
        rel = remote.replace("\\", "/").lstrip("/")
        return os.path.join(self.root, *[part for part in rel.split("/") if part])

    def _handle(self, conn):
        cwd = "/"
        passive = None
        active = None
        rest = 0
        pending_user = ""
        logged = False
        prot_p = self.tls_mode != "none"
        buf = b""

        try:
            if self.tls_mode == "implicit":
                conn = self.context.wrap_socket(conn, server_side=True)
            conn.settimeout(30)

            def send(text):
                conn.sendall(text.encode("utf-8"))

            def recv_line():
                nonlocal buf
                while b"\n" not in buf:
                    chunk = conn.recv(4096)
                    if not chunk:
                        return None
                    buf += chunk
                line, _, buf = buf.partition(b"\n")
                return line.rstrip(b"\r").decode("utf-8", "replace")

            def make_passive():
                sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                sock.bind(("127.0.0.1", 0))
                sock.listen(1)
                return sock

            def open_data():
                nonlocal passive, active
                if active is not None:
                    sock = socket.create_connection(active, timeout=10)
                    active = None
                else:
                    if passive is None:
                        return None
                    sock, _ = passive.accept()
                    passive.close()
                    passive = None
                if self.tls_mode != "none" and prot_p:
                    sock = self.context.wrap_socket(sock, server_side=True)
                return sock

            send("220 P23 test FTP ready\r\n")
            while True:
                text = recv_line()
                if text is None:
                    break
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
                if cmd == "AUTH":
                    if self.tls_mode == "explicit" and arg.upper() == "TLS":
                        send("234 Proceed with negotiation\r\n")
                        conn = self.context.wrap_socket(conn, server_side=True)
                        buf = b""
                    else:
                        send("502 AUTH not supported\r\n")
                    continue
                if not logged:
                    send("530 Please login first\r\n")
                    continue

                if cmd == "PBSZ":
                    send("200 PBSZ=0\r\n")
                elif cmd == "PROT":
                    prot_p = arg.upper() == "P"
                    send("200 PROT=%s\r\n" % arg.upper())
                elif cmd == "SYST":
                    send("215 UNIX Type: L8\r\n")
                elif cmd == "FEAT":
                    conn.sendall(b"211-Features:\r\n EPSV\r\n PASV\r\n REST STREAM\r\n"
                                 b" SIZE\r\n MDTM\r\n MLSD\r\n211 End\r\n")
                elif cmd == "TYPE":
                    send("200 Type set\r\n")
                elif cmd == "PWD":
                    send('257 "%s" is current directory\r\n' % cwd)
                elif cmd == "CWD":
                    target = self._resolve(cwd, arg)
                    if os.path.isdir(self._local(target)):
                        cwd = target
                        send("250 Directory changed\r\n")
                    else:
                        send("550 No such directory\r\n")
                elif cmd == "NOOP":
                    send("200 OK\r\n")
                elif cmd == "EPSV":
                    self._epsv_count += 1
                    self._passive_count += 1
                    if not self.allow_epsv:
                        send("500 EPSV not understood\r\n")
                        continue
                    if self.epsv_429_once and self._epsv_count == 1:
                        send("429 Too Many Connections\r\n")
                        continue
                    if passive:
                        passive.close()
                    passive = make_passive()
                    port = passive.getsockname()[1]
                    send("229 Entering Extended Passive Mode (|||%d|)\r\n" % port)
                    if self.passive_refused_once and self._passive_count == 1:
                        # 告诉客户端正确端口后立即关闭 listen socket，
                        # 客户端 connectToHost 会收到 Connection Refused → 触发
                        # beginData 内部的 dataAttempt 重试（换一个被动端口）
                        passive.close()
                        passive = None
                elif cmd == "PASV":
                    self._passive_count += 1
                    if passive:
                        passive.close()
                    passive = make_passive()
                    port = passive.getsockname()[1]
                    send("227 Entering Passive Mode (127,0,0,1,%d,%d)\r\n"
                         % (port // 256, port % 256))
                    if self.passive_refused_once and self._passive_count == 1:
                        passive.close()
                        passive = None
                elif cmd == "PORT":
                    parts = arg.split(",")
                    if len(parts) != 6:
                        send("501 Bad PORT\r\n")
                        continue
                    active = (".".join(parts[:4]),
                              int(parts[4]) * 256 + int(parts[5]))
                    send("200 PORT command successful\r\n")
                elif cmd == "EPRT":
                    body = arg.strip("|").split("|")
                    if len(body) != 3:
                        send("501 Bad EPRT\r\n")
                        continue
                    active = (body[1], int(body[2]))
                    send("200 EPRT command successful\r\n")
                elif cmd in ("SIZE", "MDTM"):
                    local = self._local(self._resolve(cwd, arg))
                    if os.path.isfile(local):
                        if cmd == "SIZE":
                            send("213 %d\r\n" % os.path.getsize(local))
                        else:
                            send("213 %s\r\n"
                                 % time.strftime("%Y%m%d%H%M%S",
                                                 time.gmtime(os.path.getmtime(local))))
                    else:
                        send("550 No such file\r\n")
                elif cmd == "MKD":
                    local = self._local(self._resolve(cwd, arg))
                    if os.path.isdir(local):
                        send("550 Directory already exists\r\n")
                    else:
                        try:
                            os.makedirs(local)
                            send('257 "%s" created\r\n' % arg)
                        except OSError:
                            send("550 Cannot create directory\r\n")
                elif cmd == "RMD":
                    local = self._local(self._resolve(cwd, arg))
                    try:
                        os.rmdir(local)
                        send("250 Directory removed\r\n")
                    except OSError:
                        send("550 Cannot remove directory\r\n")
                elif cmd == "DELE":
                    local = self._local(self._resolve(cwd, arg))
                    try:
                        os.remove(local)
                        send("250 File removed\r\n")
                    except OSError:
                        send("550 Cannot remove file\r\n")
                elif cmd == "REST":
                    try:
                        rest = int(arg)
                        send("350 Restarting at %d\r\n" % rest)
                    except ValueError:
                        send("501 Bad offset\r\n")
                elif cmd in ("MLSD", "LIST"):
                    if cmd == "MLSD" and not self.allow_mlsd:
                        send("500 MLSD not understood\r\n")
                        continue
                    local = self._local(self._resolve(cwd, arg) if arg else cwd)
                    if not os.path.isdir(local):
                        send("550 No such directory\r\n")
                        continue
                    if active is None and passive is None:
                        send("425 Use PASV/PORT first\r\n")
                        continue
                    send("150 Here comes the directory listing\r\n")
                    sock = open_data()
                    if sock is None:
                        send("425 Data connection failed\r\n")
                        continue
                    lines = []
                    for name in sorted(os.listdir(local)):
                        path = os.path.join(local, name)
                        is_dir = os.path.isdir(path)
                        size = 0 if is_dir else os.path.getsize(path)
                        if cmd == "MLSD":
                            lines.append("type=%s;size=%d;modify=%s; %s"
                                         % ("dir" if is_dir else "file", size,
                                            time.strftime("%Y%m%d%H%M%S",
                                                          time.gmtime(os.path.getmtime(path))),
                                            name))
                        else:
                            perm = "drwxr-xr-x" if is_dir else "-rw-r--r--"
                            lines.append("%s 1 owner group %d Jan 01 12:00 %s"
                                         % (perm, 4096 if is_dir else size, name))
                    sock.sendall(("\r\n".join(lines) + ("\r\n" if lines else "")).encode())
                    sock.close()
                    send("226 Transfer complete\r\n")
                elif cmd in ("RETR", "STOR"):
                    local = self._local(self._resolve(cwd, arg))
                    if active is None and passive is None:
                        send("425 Use PASV/PORT first\r\n")
                        continue
                    if cmd == "RETR" and not os.path.isfile(local):
                        send("550 No such file\r\n")
                        continue
                    send("150 Opening BINARY mode data connection\r\n")
                    sock = open_data()
                    if sock is None:
                        send("425 Data connection failed\r\n")
                        continue
                    total = 0
                    if cmd == "RETR":
                        with open(local, "rb") as handle:
                            handle.seek(rest)
                            while True:
                                chunk = handle.read(65536)
                                if not chunk:
                                    break
                                sock.sendall(chunk)
                                total += len(chunk)
                        with self.lock:
                            self.rest_offsets.append(rest)
                            self.retr_bytes[arg] = self.retr_bytes.get(arg, 0) + total
                    else:
                        parent = os.path.dirname(local)
                        if parent:
                            os.makedirs(parent, exist_ok=True)
                        mode = "r+b" if (rest > 0 and os.path.isfile(local)) else "wb"
                        with open(local, mode) as handle:
                            handle.seek(rest)
                            while True:
                                chunk = sock.recv(65536)
                                if not chunk:
                                    break
                                handle.write(chunk)
                                total += len(chunk)
                            handle.truncate()
                        with self.lock:
                            self.rest_offsets.append(rest)
                            self.stor_bytes[arg] = self.stor_bytes.get(arg, 0) + total
                    rest = 0
                    sock.close()
                    send("226 Transfer complete\r\n")
                else:
                    send("502 Command not implemented\r\n")
        except (OSError, ValueError, ssl.SSLError):
            pass
        finally:
            for sock in (passive,):
                if sock:
                    try:
                        sock.close()
                    except OSError:
                        pass
            try:
                conn.close()
            except OSError:
                pass


def gen_cert(work):
    """用 openssl 生成自签证书；不可用时返回 None。"""
    openssl = shutil.which("openssl")
    if not openssl:
        return None
    cert = os.path.join(work, "cert.pem")
    key = os.path.join(work, "key.pem")
    # 某些发行版的 openssl 会把 OPENSSL_CONF 指向不存在的配置，导致 req 直接失败。
    env = dict(os.environ)
    env.pop("OPENSSL_CONF", None)
    proc = subprocess.run(
        [openssl, "req", "-x509", "-newkey", "rsa:2048", "-keyout", key, "-out", cert,
         "-days", "2", "-nodes", "-subj", "/CN=localhost",
         "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
    if proc.returncode != 0:
        return None
    return cert, key


def main():
    if not os.path.isfile(SERVER_EXE):
        print("缺少可执行文件：" + SERVER_EXE)
        return 1

    work = tempfile.mkdtemp(prefix="p23_")
    store = os.path.join(work, "store")
    os.makedirs(store, exist_ok=True)

    # ---------- C1 参数校验 ----------
    proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                       "--ftp-tls", "--ftp-tls-implicit", "--ftp-upload", "a.txt"])
    record("C1a --ftp-tls 与 --ftp-tls-implicit 互斥（退出码 1）",
           proc.returncode == 1 and "只能使用其中一种" in proc.stdout, "rc=%d" % proc.returncode)

    proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                       "--ftp-tls-insecure", "--ftp-upload", "a.txt"])
    record("C1b --ftp-tls-insecure 需要 TLS 模式",
           proc.returncode == 1 and "--ftp-tls" in proc.stdout, "rc=%d" % proc.returncode)

    proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                       "--ftp-tls", "--ftp-active", "--ftp-upload", "a.txt"])
    record("C1c --ftp-active 与 TLS 互斥",
           proc.returncode == 1 and "仅支持明文" in proc.stdout, "rc=%d" % proc.returncode)

    proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                       "--ftp-delete", "--ftp-upload", "a.txt"])
    record("C1d --ftp-delete 仅用于目录任务",
           proc.returncode == 1 and "--ftp-upload-dir" in proc.stdout, "rc=%d" % proc.returncode)

    proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                       "--ftp-tls", "--ftp-ca", os.path.join(work, "nope.pem"),
                       "--ftp-upload", "a.txt"])
    record("C1e --ftp-ca 文件不存在退出码 1",
           proc.returncode == 1 and "不存在" in proc.stdout, "rc=%d" % proc.returncode)

    proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                       "--ftp-upload-list", os.path.join(work, "nope.txt")])
    record("C1f --ftp-upload-list 文件不存在退出码 1",
           proc.returncode == 1 and "清单文件" in proc.stdout, "rc=%d" % proc.returncode)

    proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                       "--ftp-upload-dir", os.path.join(work, "no-such-dir")])
    record("C1g --ftp-upload-dir 本地目录不存在退出码 1",
           proc.returncode == 1 and "不存在" in proc.stdout, "rc=%d" % proc.returncode)

    proc = run_client(["--help"])
    needed = ["--ftp-upload-dir", "--ftp-download-dir", "--ftp-upload-resume", "--ftp-tls",
              "--ftp-tls-implicit", "--ftp-active", "--ftp-delete", "--ftp-upload-list"]
    record("C1h 帮助包含 P23 新增参数",
           proc.returncode == 0 and all(flag in proc.stdout for flag in needed),
           "rc=%d" % proc.returncode)

    # ---------- C2 目录递归上传 ----------
    local_tree = os.path.join(work, "site")
    write_file(os.path.join(local_tree, "a.txt"), b"A" * 100)
    write_file(os.path.join(local_tree, "sub", "b.bin"), payload(200 * KB, seed=3))
    os.makedirs(os.path.join(local_tree, "empty"), exist_ok=True)

    server = FtpTestServer(os.path.join(work, "ftp-dir-up"))
    server.start()
    try:
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port),
                           "--ftp-upload-dir", local_tree + "=/srv/site"])
        done = dir_done_of(proc.stdout, "ftp-push-dir")
        record("C2a 目录上传成功且目录结构一致",
               proc.returncode == 0
               and read_file(server._local("/srv/site/a.txt")) == b"A" * 100
               and read_file(server._local("/srv/site/sub/b.bin"))
               == payload(200 * KB, seed=3),
               "rc=%d" % proc.returncode)
        record("C2b 空目录也创建（MKD）",
               os.path.isdir(server._local("/srv/site/empty"))
               and "MKD" in server.command_names(),
               str(server.command_names()[:12]))
        record("C2c [DIR_DONE] op=ftp-push-dir files=2 ok=2",
               done is not None and done["files"] == 2 and done["ok"] == 2
               and done["failed"] == 0 and done["dir"] == "/srv/site",
               str(done))

        # ---------- C3 镜像删除预览 + 实际删除 ----------
        write_file(server._local("/srv/site/old.txt"), b"old")
        write_file(server._local("/srv/site/gone/x.txt"), b"x")
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port),
                           "--ftp-upload-dir", local_tree + "=/srv/site",
                           "--ftp-delete", "--dry-run"])
        plans = DELETE_PLAN_RE.findall(proc.stdout)
        record("C3a --dry-run 只输出待删清单不改远端",
               proc.returncode == 0
               and os.path.isfile(server._local("/srv/site/old.txt"))
               and os.path.isfile(server._local("/srv/site/gone/x.txt"))
               and any(p[0] == "ftp-push-dir" for p in plans),
               "rc=%d plans=%s" % (proc.returncode, plans[:4]))

        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port),
                           "--ftp-upload-dir", local_tree + "=/srv/site", "--ftp-delete"])
        deleted = DIR_DELETED_RE.search(proc.stdout)
        record("C3b --ftp-delete 删除远端多余文件并清理空目录",
               proc.returncode == 0
               and not os.path.exists(server._local("/srv/site/old.txt"))
               and not os.path.exists(server._local("/srv/site/gone"))
               and deleted is not None and deleted.group(1) == "ftp-push-dir"
               and int(deleted.group(2)) >= 2,
               "rc=%d deleted=%s" % (proc.returncode,
                                     deleted.group(0) if deleted else None))
    finally:
        server.close()

    # ---------- C4 目录递归下载 ----------
    server = FtpTestServer(os.path.join(work, "ftp-dir-down"))
    files = {
        "/pub/tree/one.txt": b"one",
        "/pub/tree/deep/two.bin": payload(120 * KB, seed=7),
    }
    for remote, data in files.items():
        write_file(server._local(remote), data)
    os.makedirs(server._local("/pub/tree/empty"), exist_ok=True)
    server.start()
    local_down = os.path.join(work, "down-tree")
    try:
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port),
                           "--ftp-download-dir", "/pub/tree=" + local_down])
        done = dir_done_of(proc.stdout, "ftp-pull-dir")
        record("C4a 目录下载内容一致（含空目录）",
               proc.returncode == 0
               and read_file(os.path.join(local_down, "one.txt")) == b"one"
               and read_file(os.path.join(local_down, "deep", "two.bin"))
               == payload(120 * KB, seed=7)
               and os.path.isdir(os.path.join(local_down, "empty")),
               "rc=%d" % proc.returncode)
        record("C4b [DIR_DONE] op=ftp-pull-dir files=2 ok=2",
               done is not None and done["files"] == 2 and done["ok"] == 2
               and done["failed"] == 0, str(done))

        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port),
                           "--ftp-download-dir", "/pub/tree=" + local_down])
        done = dir_done_of(proc.stdout, "ftp-pull-dir")
        record("C4c 再次下载按大小跳过（files=0）",
               proc.returncode == 0 and done is not None and done["files"] == 0,
               "rc=%d done=%s" % (proc.returncode, done))

        write_file(os.path.join(local_down, "stale.txt"), b"stale")
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port),
                           "--ftp-download-dir", "/pub/tree=" + local_down,
                           "--ftp-delete"])
        deleted = DIR_DELETED_RE.search(proc.stdout)
        record("C4d 下载镜像删除本地多余文件",
               proc.returncode == 0
               and not os.path.exists(os.path.join(local_down, "stale.txt"))
               and deleted is not None and deleted.group(1) == "ftp-pull-dir",
               "rc=%d" % proc.returncode)
    finally:
        server.close()

    # ---------- C5 清单文件批量上传 ----------
    server = FtpTestServer(os.path.join(work, "ftp-list"))
    server.start()
    try:
        a = os.path.join(work, "list-a.txt")
        b = os.path.join(work, "list-b.txt")
        write_file(a, b"alpha")
        write_file(b, b"beta")
        manifest = os.path.join(work, "upload.txt")
        write_file(manifest, ("# comment\r\n\r\n%s=/m/a.txt\r\n%s=/m/b.txt\r\n"
                              % (a, b)).encode())
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port),
                           "--ftp-upload-list", manifest])
        record("C5 清单文件批量上传（忽略注释与空行）",
               proc.returncode == 0
               and read_file(server._local("/m/a.txt")) == b"alpha"
               and read_file(server._local("/m/b.txt")) == b"beta",
               "rc=%d" % proc.returncode)
    finally:
        server.close()

    # ---------- C6 上传续传 ----------
    big = payload(512 * KB, seed=88)
    server = FtpTestServer(os.path.join(work, "ftp-resume"))
    write_file(server._local("/resume.bin"), big[:100 * KB])
    server.start()
    try:
        local_big = os.path.join(work, "resume-src.bin")
        write_file(local_big, big)
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port), "--ftp-upload-resume",
                           "--ftp-upload", local_big + "=/resume.bin"])
        record("C6a --ftp-upload-resume 从远端残片续传",
               proc.returncode == 0
               and read_file(server._local("/resume.bin")) == big
               and server.rest_offsets == [100 * KB]
               and server.stor_bytes.get("/resume.bin") == len(big) - 100 * KB,
               "rc=%d rest=%s stor=%s" % (proc.returncode, server.rest_offsets,
                                          server.stor_bytes))

        # 远端比本地大：不可当作同源残片，必须拒绝
        write_file(server._local("/bigger.bin"), big + b"tail")
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port), "--ftp-upload-resume",
                           "--ftp-upload", local_big + "=/bigger.bin"])
        done = file_done_of(proc.stdout, "ftp-push")
        record("C6b 远端更大时拒绝续传（exists/退出码 4）",
               proc.returncode == 4 and done is not None and done["code"] == "exists",
               "rc=%d done=%s" % (proc.returncode, done))
    finally:
        server.close()

    # ---------- C7 MLSD 不可用时回退 LIST ----------
    server = FtpTestServer(os.path.join(work, "ftp-list-fallback"), allow_mlsd=False)
    write_file(server._local("/legacy/a.txt"), b"legacy")
    server.start()
    target = os.path.join(work, "legacy-down")
    try:
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port),
                           "--ftp-download-dir", "/legacy=" + target])
        names = server.command_names()
        record("C7 MLSD 被拒后回退 LIST",
               proc.returncode == 0 and read_file(os.path.join(target, "a.txt")) == b"legacy"
               and "MLSD" in names and "LIST" in names,
               "rc=%d cmds=%s" % (proc.returncode, names[:10]))
    finally:
        server.close()

    # ---------- C8 主动模式 ----------
    server = FtpTestServer(os.path.join(work, "ftp-active"))
    write_file(server._local("/active/pull.bin"), payload(80 * KB, seed=12))
    server.start()
    try:
        src_active = os.path.join(work, "active-src.bin")
        write_file(src_active, payload(60 * KB, seed=13))
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port), "--ftp-active",
                           "--ftp-upload", src_active + "=/active/push.bin"])
        record("C8a 主动模式上传（PORT）",
               proc.returncode == 0
               and read_file(server._local("/active/push.bin"))
               == payload(60 * KB, seed=13)
               and "PORT" in server.command_names(),
               "rc=%d cmds=%s" % (proc.returncode, server.command_names()[:6]))

        target = os.path.join(work, "active-pull.bin")
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port), "--ftp-active",
                           "--ftp-download", "/active/pull.bin=" + target])
        record("C8b 主动模式下载（PORT）",
               proc.returncode == 0
               and read_file(target) == payload(80 * KB, seed=12),
               "rc=%d" % proc.returncode)
    finally:
        server.close()

    # ---------- C9 FTPS ----------
    src_tls = os.path.join(work, "tls-src.bin")
    write_file(src_tls, payload(70 * KB, seed=21))
    certs = gen_cert(work)
    tls_runtime = openssl_runtime_dir()
    if certs is None:
        skip("C9 FTPS 显式/隐式成功用例", "未找到 openssl")
    elif tls_runtime is None:
        skip("C9 FTPS 显式/隐式成功用例",
             "缺少 OpenSSL 1.1 运行时（可设 P23_OPENSSL_DIR 指定目录）")
    else:
        cert, key = certs
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(cert, key)

        def tls_unavailable(proc):
            if "tls_unavailable" in proc.stdout:
                skip("C9 FTPS 显式/隐式成功用例", "客户端 TLS 运行时不可用")
                return True
            return False

        server = FtpTestServer(os.path.join(work, "ftp-tls-explicit"),
                               tls_mode="explicit", context=context)
        server.start()
        try:
            proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                               "--ftp-port", str(server.port), "--ftp-tls",
                               "--ftp-tls-insecure",
                               "--ftp-upload", src_tls + "=/tls/a.bin"],
                              extra_path=tls_runtime)
            if not tls_unavailable(proc):
                record("C9a 显式 FTPS 上传（AUTH TLS + PROT P）",
                       proc.returncode == 0
                       and read_file(server._local("/tls/a.bin")) == payload(70 * KB, seed=21)
                       and "AUTH" in server.command_names()
                       and "PROT" in server.command_names(),
                       "rc=%d cmds=%s" % (proc.returncode, server.command_names()[:8]))
        finally:
            server.close()

        server = FtpTestServer(os.path.join(work, "ftp-tls-implicit"),
                               tls_mode="implicit", context=context)
        write_file(server._local("/tls/b.bin"), payload(90 * KB, seed=22))
        server.start()
        try:
            target = os.path.join(work, "tls-down.bin")
            proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                               "--ftp-port", str(server.port), "--ftp-tls-implicit",
                               "--ftp-tls-insecure",
                               "--ftp-download", "/tls/b.bin=" + target],
                              extra_path=tls_runtime)
            if not tls_unavailable(proc):
                record("C9b 隐式 FTPS 下载（连接即握手）",
                       proc.returncode == 0
                       and read_file(target) == payload(90 * KB, seed=22),
                       "rc=%d" % proc.returncode)
        finally:
            server.close()

        # 证书校验：--ftp-ca + IP SAN（证书含 IP:127.0.0.1）
        server = FtpTestServer(os.path.join(work, "ftp-tls-ca"),
                               tls_mode="explicit", context=context)
        write_file(server._local("/tls/c.bin"), b"ca-ok")
        server.start()
        try:
            target = os.path.join(work, "tls-ca.bin")
            proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                               "--ftp-port", str(server.port), "--ftp-tls",
                               "--ftp-ca", cert,
                               "--ftp-download", "/tls/c.bin=" + target],
                              extra_path=tls_runtime)
            if not tls_unavailable(proc):
                record("C9c --ftp-ca 校验证书链与主机名",
                       proc.returncode == 0 and read_file(target) == b"ca-ok",
                       "rc=%d" % proc.returncode)
        finally:
            server.close()

        # 证书不受信：用另一张自签证书当 CA，必须拒绝连接
        other_dir = os.path.join(work, "other-ca")
        os.makedirs(other_dir)
        other = gen_cert(other_dir)
        if other:
            server = FtpTestServer(os.path.join(work, "ftp-tls-badca"),
                                   tls_mode="explicit", context=context)
            write_file(server._local("/tls/d.bin"), b"bad")
            server.start()
            try:
                target = os.path.join(work, "tls-bad.bin")
                proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                                   "--ftp-port", str(server.port), "--ftp-tls",
                                   "--ftp-ca", other[0],
                                   "--ftp-download", "/tls/d.bin=" + target],
                                  extra_path=tls_runtime)
                done = file_done_of(proc.stdout, "ftp-pull")
                if not tls_unavailable(proc):
                    record("C9d 证书不受信 -> tls_error/退出码 3",
                           proc.returncode == 3 and done is not None
                           and done["code"] == "tls_error" and not os.path.exists(target),
                           "rc=%d done=%s" % (proc.returncode, done))
            finally:
                server.close()

    # ---------- C10 明文服务器 + --ftp-tls ----------
    server = FtpTestServer(os.path.join(work, "ftp-tls-plain"))
    server.start()
    try:
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port), "--ftp-tls",
                           "--ftp-tls-insecure", "--ftp-upload",
                           src_tls + "=/x.bin"], extra_path=tls_runtime)
        done = file_done_of(proc.stdout, "ftp-push")
        if tls_runtime is None or "tls_unavailable" in proc.stdout:
            skip("C10 服务器不支持 AUTH TLS", "缺少 OpenSSL 1.1 运行时")
        else:
            record("C10 服务器不支持 AUTH TLS -> ftp_error/退出码 3",
                   proc.returncode == 3 and done is not None and done["code"] == "ftp_error",
                   "rc=%d done=%s" % (proc.returncode, done))
    finally:
        server.close()

    # ---------- C11 被动模式健壮性 ----------
    # C11a: EPSV 返回 429（Too Many Connections），客户端应等 200ms 后重试成功
    write_file(os.path.join(work, "p11a.bin"), payload(60 * KB, seed=41))
    server = FtpTestServer(os.path.join(work, "p11a"), epsv_429_once=True)
    server.start()
    try:
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port), "--ftp-upload",
                           os.path.join(work, "p11a.bin") + "=/p11a.bin"])
        cmds = server.command_names()
        record("C11a EPSV 429 重试 → 成功",
               proc.returncode == 0
               and cmds.count("EPSV") == 2
               and cmds.count("STOR") == 1
               and os.path.exists(server._local("/p11a.bin"))
               and read_file(server._local("/p11a.bin")) == payload(60 * KB, seed=41),
               "rc=%d cmds=%s" % (proc.returncode, cmds))
    finally:
        server.close()

    # C11b: 被动端口 listen 后立即关闭 → 客户端 connectToHost 被拒 →
    # cleanup → 重新 EPSV → 换新端口成功
    write_file(os.path.join(work, "p11b.bin"), payload(60 * KB, seed=42))
    server = FtpTestServer(os.path.join(work, "p11b"), passive_refused_once=True)
    server.start()
    try:
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port), "--ftp-upload",
                           os.path.join(work, "p11b.bin") + "=/p11b.bin"])
        cmds = server.command_names()
        record("C11b 被动端口被拒 → 换端口重试成功",
               proc.returncode == 0
               and cmds.count("EPSV") == 2
               and os.path.exists(server._local("/p11b.bin")),
               "rc=%d cmds=%s" % (proc.returncode, cmds))
    finally:
        server.close()

    # ---------- C12 批量下载：多次 --ftp-download + --ftp-download-list ----------
    server = FtpTestServer(os.path.join(work, "ftp-batch-dl"))
    # 远端预置三个文件
    batch_files = {
        "/dl/a.bin": payload(20 * KB, seed=11),
        "/dl/b.bin": payload(40 * KB, seed=22),
        "/dl/sub/c.bin": payload(10 * KB, seed=33),
    }
    for remote, data in batch_files.items():
        write_file(server._local(remote), data)
    server.start()
    batch_dir = os.path.join(work, "batch-out")
    os.makedirs(batch_dir, exist_ok=True)
    try:
        # C12a: 多次 --ftp-download 显式列出
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port),
                           "--ftp-download", "/dl/a.bin=" + os.path.join(batch_dir, "a.bin"),
                           "--ftp-download", "/dl/b.bin=" + os.path.join(batch_dir, "b.bin"),
                           "--ftp-download", "/dl/sub/c.bin=" + os.path.join(batch_dir, "c.bin")])
        fa = [m for m in FILE_DONE_RE.finditer(proc.stdout) if m.group(2) == "ftp-pull"]
        record("C12a 多次 --ftp-download 三个文件",
               proc.returncode == 0 and len(fa) == 3
               and read_file(os.path.join(batch_dir, "a.bin")) == batch_files["/dl/a.bin"]
               and read_file(os.path.join(batch_dir, "b.bin")) == batch_files["/dl/b.bin"]
               and read_file(os.path.join(batch_dir, "c.bin")) == batch_files["/dl/sub/c.bin"],
               "rc=%d files=%d" % (proc.returncode, len(fa)))

        # C12b: --ftp-download-list 清单文件
        manifest = os.path.join(work, "dl-manifest.txt")
        manifest_text = (
            "# 下载清单测试\n"
            "\n"
            "/dl/a.bin=" + os.path.join(batch_dir, "a2.bin") + "\r\n"
            "/dl/b.bin=" + os.path.join(batch_dir, "b2.bin") + "\r\n"
            "# c.bin 用默认本地名（单独子目录避免与 C12a 冲突）\n"
            "/dl/sub/c.bin=" + os.path.join(batch_dir, "manifest-c-default", "c.bin") + "\r\n"
        )
        write_file(manifest, manifest_text.encode())
        proc = run_client(["--store-dir", store, "--ftp-host", "127.0.0.1",
                           "--ftp-port", str(server.port),
                           "--ftp-download-list", manifest])
        fb = [m for m in FILE_DONE_RE.finditer(proc.stdout) if m.group(2) == "ftp-pull"]
        c_path = os.path.join(batch_dir, "manifest-c-default", "c.bin")
        record("C12b --ftp-download-list 清单文件",
               proc.returncode == 0 and len(fb) == 3
               and read_file(os.path.join(batch_dir, "a2.bin")) == batch_files["/dl/a.bin"]
               and read_file(os.path.join(batch_dir, "b2.bin")) == batch_files["/dl/b.bin"]
               and read_file(c_path) == batch_files["/dl/sub/c.bin"],
               "rc=%d files=%d" % (proc.returncode, len(fb)))
    finally:
        server.close()

    failed = [name for name, ok, _ in results if not ok]
    print("\nP23: %d/%d passed" % (len(results) - len(failed), len(results)))
    if failed:
        print("FAILED: " + ", ".join(failed))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
