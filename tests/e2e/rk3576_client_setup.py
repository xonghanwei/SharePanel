#!/usr/bin/env python3
"""在 RK3576 (aarch64 Linux) 上部署并启动连接 192.168.1.13 的 SharePanel 客户端。

前置：
  - RK3576 可达：默认 192.168.1.29:22，root/123456
  - RK3576 自带 g++ / Qt6 开发包（Ubuntu 22.04，Qt6 6.2.4）
  - 本机安装 paramiko；PostgreSQL 中已有 rk3576-client/rk3576-secret/guid-rk3576-client (1001)

用法：
    python tests/e2e/rk3576_client_setup.py --rk-host 192.168.1.29 \
        --server-host 192.168.1.13 --rk-password 123456
"""
import argparse
import posixpath
import subprocess
import sys
import time
from pathlib import Path

import paramiko

ROOT = Path(__file__).resolve().parents[2]


def connect(host, user, password, timeout=15):
    c = paramiko.SSHClient()
    c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    c.connect(host, username=user, password=password, timeout=timeout)
    return c


def run(c, cmd, timeout=600):
    _, out, err = c.exec_command(cmd, timeout=timeout)
    rc = out.channel.recv_exit_status()
    text = out.read().decode("utf-8", errors="replace")
    error = err.read().decode("utf-8", errors="replace")
    if rc != 0:
        raise RuntimeError("remote command failed (%d): %s\n%s\n%s" % (rc, cmd, text[-2000:], error[-2000:]))
    return text


def sync_sources(c, remote_dir):
    files = [f for f in subprocess.check_output(
        ["git", "-C", str(ROOT), "ls-files", "-z"]).decode("utf-8").split("\0") if f]
    # 只同步源码/文档，排除所有构建产物与二进制库
    files = [f for f in files if not f.startswith("build") and not f.endswith((".so", ".a", ".dll", ".exe"))]
    sftp = c.open_sftp()
    dirs = set()
    for rel in files:
        cur = ""
        for part in rel.split("/")[:-1]:
            cur = cur + "/" + part if cur else part
            if cur not in dirs:
                full = posixpath.join(remote_dir, cur)
                try:
                    sftp.stat(full)
                except IOError:
                    sftp.mkdir(full)
                dirs.add(cur)
        sftp.put(str(ROOT / rel), posixpath.join(remote_dir, rel))
    sftp.close()
    return len(files)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rk-host", default="192.168.1.29")
    ap.add_argument("--rk-user", default="root")
    ap.add_argument("--rk-password", default="123456")
    ap.add_argument("--server-host", default="192.168.1.13")
    ap.add_argument("--server-port", type=int, default=19600)
    ap.add_argument("--web-port", type=int, default=18080)
    ap.add_argument("--remote-dir", default="/root/sharepanel-client-13")
    ap.add_argument("--skip-build", action="store_true", help="reuse existing arm64 build")
    ap.add_argument("--account", default="rk3576-client")
    ap.add_argument("--password", default="rk3576-secret")
    ap.add_argument("--guid", default="guid-rk3576-client")
    args = ap.parse_args()

    print("[rk3576] connecting %s@%s" % (args.rk_user, args.rk_host), flush=True)
    rk = connect(args.rk_host, args.rk_user, args.rk_password)
    try:
        run(rk, "mkdir -p %s" % args.remote_dir)
        if not args.skip_build:
            count = sync_sources(rk, args.remote_dir)
            print("[rk3576] synced %d source files" % count, flush=True)

        cfg_cmd = (
            "mkdir -p /root/.local/share/SharePanel/sharepanel-node && "
            "printf '{\"serverHost\":\"%s\",\"serverPort\":%d}\\n' > "
            "/root/.local/share/SharePanel/sharepanel-node/web-client-config.json"
        ) % (args.server_host, args.web_port)
        run(rk, cfg_cmd)

        if not args.skip_build:
            build_cmd = (
                "cd %s && cmake -S . -B build-arm64 -DCMAKE_BUILD_TYPE=Release "
                "-DSHAREPANEL_BUILD_TESTS=OFF -DSHAREPANEL_BUILD_EXAMPLES=OFF "
                "-DSHAREPANEL_BUILD_TOOLS=OFF -DSHAREPANEL_BUILD_UI=OFF "
                "-DSHAREPANEL_BUILD_ADMIN_UI=OFF && "
                "cmake --build build-arm64 --target sharepanel-node -j4"
            ) % args.remote_dir
            print("[rk3576] building sharepanel-node ...", flush=True)
            print(run(rk, build_cmd, timeout=900)[-2000:], flush=True)

        start_cmd = (
            "if [ -f /var/run/sharepanel-rk3576-client.pid ]; then "
            "kill $(cat /var/run/sharepanel-rk3576-client.pid) 2>/dev/null || true; fi; "
            "setsid nohup %s/build-arm64/apps/sharepanel-node/sharepanel-node "
            "--mode client --host %s --tcp-port %d --udp-port 0 --ws-port 0 "
            "--group-id 1001 --client-account %s --client-password %s "
            "--guid %s --name RK3576Client --web-proxy-port 0 "
            "> /var/log/sharepanel-rk3576-client.log 2>&1 < /dev/null & "
            "echo $! > /var/run/sharepanel-rk3576-client.pid"
        ) % (args.remote_dir, args.server_host, args.server_port,
             args.account, args.password, args.guid)
        run(rk, start_cmd)
        time.sleep(2)
        print(run(rk, "ps -p $(cat /var/run/sharepanel-rk3576-client.pid) -o pid,cmd || true; tail -10 /var/log/sharepanel-rk3576-client.log"))
        print("[rk3576] client started", flush=True)
    finally:
        rk.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
