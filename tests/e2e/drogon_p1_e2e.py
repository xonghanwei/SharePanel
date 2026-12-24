#!/usr/bin/env python3
"""P0/P1 Drogon 升级 Web 栈端到端测试（新旧 Web 并行 + 降级回退）。

验证：
  DP-01 旧 QTcpServer Web 与 Drogon Web 同时监听，页面与 displayName 一致
  DP-02 两套 Web 的只读 API 契约逐路径一致
  DP-03 经 Drogon 端口写入统一日志后，旧 Web 与新 Web 查询结果一致并落盘
  DP-04 经 Drogon 端口执行 UI 显隐与进程控制，状态在旧 Web 中可见，/api/logs 仍 404
  DP-05 默认关闭 Drogon 端口时完全回退到旧 Web，业务不中断
  DP-06 100 并发请求 Drogon Web 无错误、无超时
  DP-07 SIGTERM 优雅退出，Drogon IO 线程正常 join，无卡死
"""
import argparse
import concurrent.futures
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def request(port, method, path, body=None, timeout=8):
    url = "http://127.0.0.1:%d%s" % (port, path)
    data = None
    headers = {"Accept": "application/json"}
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", errors="replace")
            return resp.status, raw
    except urllib.error.HTTPError as exc:
        return exc.code, exc.read().decode("utf-8", errors="replace")


def json_request(port, method, path, body=None):
    status, raw = request(port, method, path, body)
    try:
        return status, json.loads(raw)
    except ValueError:
        return status, {"raw": raw}


def wait_ready(port, path="/api/health", timeout=12):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            status, _ = request(port, "GET", path, timeout=1)
            if status == 200:
                return True
        except Exception:
            pass
        time.sleep(0.15)
    return False


def terminate(proc, timeout=10):
    if proc is None or proc.poll() is not None:
        return True
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=timeout)
        return True
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=3)
        return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log-bin", required=True)
    ap.add_argument("--supervisor-bin", required=True)
    args = ap.parse_args()

    results = []

    def check(case, ok, detail=""):
        results.append((case, bool(ok), detail))
        print("%s %-6s %s" % ("PASS" if ok else "FAIL", case, detail))

    # DP-01 starts two Drogon instances (log server + supervisor) at the same
    # time, verifying enableReusePort(true) removes the /tmp/drogon.lock
    # single-instance restriction without needing to patch Drogon itself.
    tmp = tempfile.mkdtemp(prefix="drogon-p1-")
    procs = []
    try:
        log_legacy = free_port()
        log_drogon = free_port()
        sup_legacy = free_port()
        sup_drogon = free_port()
        storage = os.path.join(tmp, "logs")
        os.makedirs(storage, exist_ok=True)
        log_out = open(os.path.join(tmp, "log-server.out"), "w", encoding="utf-8")
        sup_out = open(os.path.join(tmp, "supervisor.out"), "w", encoding="utf-8")

        log_proc = subprocess.Popen(
            [args.log_bin, "--host", "127.0.0.1", "--port", str(log_legacy),
             "--drogon-web-port", str(log_drogon), "--storage-dir", storage],
            stdout=log_out, stderr=subprocess.STDOUT)
        procs.append(log_proc)

        cfg_path = os.path.join(tmp, "supervisor.json")
        cfg = {
            "socket": "drogon-p1-%d" % os.getpid(),
            "log": os.path.join(tmp, "supervisor-events"),
            "web": {"host": "127.0.0.1", "port": sup_legacy, "enabled": True},
            "processes": [{
                "name": "demo-worker",
                "displayName": "测试进程",
                "command": "/bin/sleep",
                "args": ["300"],
                "restart": {"enabled": False},
            }],
        }
        with open(cfg_path, "w", encoding="utf-8") as fp:
            json.dump(cfg, fp)
        sup_proc = subprocess.Popen(
            [args.supervisor_bin, "daemon", "--config", cfg_path,
             "--drogon-web-port", str(sup_drogon)],
            stdout=sup_out, stderr=subprocess.STDOUT)
        procs.append(sup_proc)

        ok = wait_ready(log_legacy) and wait_ready(log_drogon) and \
             wait_ready(sup_legacy) and wait_ready(sup_drogon)
        check("DP-01", ok,
              "legacy=%d/%d drogon=%d/%d all ready" %
              (log_legacy, sup_legacy, log_drogon, sup_drogon))
        if not ok:
            return 1

        # Page & displayName parity
        for label, legacy, drogon in [("log", log_legacy, log_drogon),
                                      ("supervisor", sup_legacy, sup_drogon)]:
            s1, page1 = request(legacy, "GET", "/")
            s2, page2 = request(drogon, "GET", "/")
            check("DP-01", s1 == 200 and s2 == 200 and page1 == page2,
                  "%s HTML identical (%d bytes)" % (label, len(page2)))
        _, l_state = json_request(log_legacy, "GET", "/api/state")
        _, l_dstate = json_request(log_drogon, "GET", "/api/state")
        _, s_state = json_request(sup_legacy, "GET", "/api/state")
        _, s_dstate = json_request(sup_drogon, "GET", "/api/state")
        check("DP-01", l_state.get("displayName") == "日志服务器" and
              l_dstate.get("displayName") == "日志服务器" and
              s_state.get("displayName") == "守护进程" and
              s_dstate.get("displayName") == "守护进程",
              "displayName parity on both stacks")

        # Read-only API parity: normalize port-dependent fields
        def normalize(obj, ports):
            text = json.dumps(obj, sort_keys=True, ensure_ascii=False)
            for p in ports:
                text = text.replace(str(p), "<PORT>")
            return text

        ports = [log_legacy, log_drogon, sup_legacy, sup_drogon]
        mismatches = []
        for port_pair, paths in [
            ((log_legacy, log_drogon),
             ["/api/state", "/api/servers", "/api/dates", "/api/health",
              "/api/logs?limit=20", "/api/logs?limit=0"]),
            ((sup_legacy, sup_drogon),
             ["/api/state", "/api/status", "/api/health", "/api/logs"]),
        ]:
            for path in paths:
                st1, b1 = json_request(port_pair[0], "GET", path)
                st2, b2 = json_request(port_pair[1], "GET", path)
                if st1 != st2 or normalize(b1, ports) != normalize(b2, ports):
                    mismatches.append("%s %s (%s vs %s)" % (path, st1, st2, ""))
        check("DP-02", not mismatches, "mismatches=%s" % mismatches)

        # Ingest via Drogon -> visible via both stacks & disk
        day = time.strftime("%Y-%m-%d")
        marker = "drogon-p1-%d" % os.getpid()
        st, ingested = json_request(
            log_drogon, "POST", "/api/ingest",
            {"timestamp": day + " 12:00:00.000", "server": "升级测试服务器",
             "event": "drogon.p1.marker", "type": "INFO", "message": marker})
        _, l1 = json_request(log_legacy, "GET", "/api/logs?limit=0&date=" + day)
        _, l2 = json_request(log_drogon, "GET", "/api/logs?limit=0&date=" + day)
        found = [e for e in l1.get("entries", []) if e.get("message") == marker]
        found2 = [e for e in l2.get("entries", []) if e.get("message") == marker]
        disk = os.path.join(storage, "升级测试服务器", day + ".jsonl")
        on_disk = os.path.isfile(disk) and marker in open(disk, encoding="utf-8").read()
        check("DP-03", st == 200 and ingested.get("accepted") == 1 and
              len(found) == 1 and len(found2) == 1 and on_disk,
              "accepted=%s legacy=%d drogon=%d disk=%s" %
              (ingested.get("accepted"), len(found), len(found2), on_disk))

        # Control via Drogon -> visible on legacy; no /api/logs
        st_hide, hide = json_request(
            sup_drogon, "POST", "/api/ui/visibility", {"visible": False})
        st_start, started = json_request(
            sup_drogon, "POST", "/api/process/start", {"name": "demo-worker"})
        worker_state = None
        for _ in range(20):
            _, st_after = json_request(sup_legacy, "GET", "/api/state")
            worker_state = next(
                (p.get("state") for p in st_after.get("processes", [])
                 if p.get("name") == "demo-worker"), None)
            if worker_state == "running":
                break
            time.sleep(0.15)
        st_bad, _ = json_request(sup_drogon, "GET", "/api/logs")
        st_unknown, _ = json_request(
            sup_drogon, "POST", "/api/process/start", {"name": "does-not-exist"})
        check("DP-04", st_hide == 200 and hide.get("ok") is True and
              hide.get("visible") is False and st_start == 200 and
              started.get("ok") is True and worker_state == "running" and
              st_bad == 404 and st_unknown == 400,
              "uiVisibility=%s worker=%s /api/logs=%d unknown=%d" %
              (hide.get("visible"), worker_state, st_bad, st_unknown))

        # 100 concurrent requests on Drogon ports
        def hit(i):
            p, path = (log_drogon, "/api/state") if i % 2 == 0 else (sup_drogon, "/api/state")
            code, _ = request(p, "GET", path, timeout=6)
            return code

        with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
            codes = list(pool.map(hit, range(100)))
        check("DP-06", all(c == 200 for c in codes),
              "100 concurrent requests ok=%d/100" % sum(1 for c in codes if c == 200))

        # Rollback: stop Drogon-enabled processes, restart without --drogon-web-port
        ok_stop = terminate(log_proc) and terminate(sup_proc)
        log_out.close()
        sup_out.close()
        rollback_log = free_port()
        rollback_sup = free_port()
        log_out2 = open(os.path.join(tmp, "log-rollback.out"), "w", encoding="utf-8")
        sup_out2 = open(os.path.join(tmp, "sup-rollback.out"), "w", encoding="utf-8")
        log_proc = subprocess.Popen(
            [args.log_bin, "--host", "127.0.0.1", "--port", str(rollback_log),
             "--storage-dir", storage],
            stdout=log_out2, stderr=subprocess.STDOUT)
        procs.append(log_proc)
        sup_proc = subprocess.Popen(
            [args.supervisor_bin, "daemon", "--config", cfg_path,
             "--web-port", str(rollback_sup)],
            stdout=sup_out2, stderr=subprocess.STDOUT)
        procs.append(sup_proc)
        ok_ready = wait_ready(rollback_log) and wait_ready(rollback_sup)
        _, rb_logs = json_request(rollback_log, "GET", "/api/logs?limit=0&date=" + day)
        rb_sup = {}
        if ok_ready:
            _, rb_sup = json_request(rollback_sup, "GET", "/api/state")
        check("DP-05", ok_stop and ok_ready and
              any(e.get("message") == marker for e in rb_logs.get("entries", [])) and
              rb_sup.get("displayName") == "守护进程",
              "legacy-only rollback ready=%s stop=%s logs=%d" %
              (ok_ready, ok_stop, len(rb_logs.get("entries", []))))

        ok_exit = terminate(log_proc) and terminate(sup_proc)
        check("DP-07", ok_exit, "both processes exited cleanly on SIGTERM")
        log_out2.close()
        sup_out2.close()
    finally:
        for p in procs:
            terminate(p)
        shutil.rmtree(tmp, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    print("TOTAL %d/%d PASS" % (passed, len(results)))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
