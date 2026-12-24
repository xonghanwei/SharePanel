#!/usr/bin/env python3
"""End-to-end verification of the mandatory software watchdog for all servers.

Covers:
  WD-01 every supervised process binary declares --watchdog-timeout-ms and
        production outputs show the watchdog enabled
  WD-02 watchdog self-test: blocked event loop emits unified-log timeout entry
        and terminates the process with exit code 70
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import urllib.request


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--supervisor", default="http://127.0.0.1:19620")
    ap.add_argument("--config", default="/home/xong/SHarePanelSupervisor/config/sharepanel-supervisor.json")
    ap.add_argument("--log-server-bin",
                    default="/home/xong/SHarePanelLogServer/build-linux/sharepanel-log-server")
    args = ap.parse_args()

    results = []

    def check(case, cond, detail):
        results.append((case, bool(cond), detail))
        print("[%s] %-6s -> %s" % ("PASS" if cond else "FAIL", case, detail))

    with urllib.request.urlopen(args.supervisor + "/api/state", timeout=8) as resp:
        state = json.loads(resp.read().decode("utf-8"))
    procs = state.get("processes", [])
    with open(args.config, "r", encoding="utf-8") as fp:
        cfg = json.load(fp)
    cfg_by_name = {p["name"]: p for p in cfg.get("processes", [])}

    missing_cli = []
    missing_log = []
    for p in procs:
        name = p.get("name", "")
        # systemd-launched supervisor itself is not in the managed config
        entry = cfg_by_name.get(name)
        if not entry:
            continue
        command = entry.get("command", "")
        # Some processes are launched through /bin/bash -c "exec env ... <binary> ..."
        # so resolve the real executable from the args script when needed.
        if command.endswith("/bash") or command.endswith("/sh"):
            joined = " ".join(entry.get("args", []))
            match = re.search(r"(/\S+/((?:sharepanel|player|FileServer)[A-Za-z0-9_-]*))(?:\s|$)", joined)
            if match:
                command = match.group(1)
        if not command or not os.path.isfile(command):
            missing_cli.append(name + ":binary")
            continue
        try:
            env = os.environ.copy()
            env["QT_QPA_PLATFORM"] = "offscreen"
            out = subprocess.run([command, "--help"], stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT, timeout=8, env=env)
            text = out.stdout.decode("utf-8", errors="replace")
            if "--watchdog-timeout-ms" not in text:
                missing_cli.append(name)
        except Exception as exc:  # noqa: BLE001
            missing_cli.append("%s:%s" % (name, type(exc).__name__))
        stdout_name = entry.get("stdout", "")
        log_path = os.path.join(cfg.get("log", "/home/xong/logs/supervisor"), stdout_name) if stdout_name else ""
        err_path = os.path.join(cfg.get("log", "/home/xong/logs/supervisor"),
                                entry.get("stderr", "")) if entry.get("stderr") else ""
        found = False
        for path in (log_path, err_path):
            if path and os.path.isfile(path):
                try:
                    with open(path, "r", encoding="utf-8", errors="replace") as fp:
                        content = fp.read()
                        if "[watchdog] enabled" in content or "watchdog enabled timeoutMs=" in content:
                            found = True
                            break
                except OSError:
                    pass
        if not found:
            missing_log.append(name)

    non_server = [p.get("name") for p in procs
                  if p.get("name", "").startswith("player-") or p.get("name", "").endswith("-ui")]
    check("WD-01", len(procs) == 7 and not non_server and not missing_cli,
          "processes=%d nonServer=%s missingCli=%s" % (
              len(procs), ",".join(non_server) or "none", ",".join(missing_cli) or "none"))
    check("WD-01", not missing_log,
          "production watchdog enabled logs missing=%s" % (",".join(missing_log) or "none"))

    # WD-02: self-test on the lightweight log server (no database required)
    with tempfile.TemporaryDirectory(prefix="sp-watchdog-") as tmp:
        free_port = 29930
        for candidate in range(29930, 29960):
            import socket
            s = socket.socket()
            try:
                s.bind(("127.0.0.1", candidate))
                free_port = candidate
                break
            except OSError:
                continue
            finally:
                s.close()
        cmd = [
            args.log_server_bin,
            "--host", "127.0.0.1",
            "--port", str(free_port),
            "--storage-dir", tmp,
            "--watchdog-timeout-ms", "600",
            "--watchdog-heartbeat-ms", "100",
            "--watchdog-self-test-ms", "1500",
        ]
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              timeout=20)
        out = proc.stdout.decode("utf-8", errors="replace")
        err = proc.stderr.decode("utf-8", errors="replace")
        entry = None
        for line in err.splitlines():
            if '"watchdog.timeout"' in line:
                try:
                    entry = json.loads(line)
                except ValueError:
                    pass
        ok = (proc.returncode == 70 and entry is not None
              and entry.get("event") == "watchdog.timeout"
              and entry.get("type") == "ERROR"
              and entry.get("server") == "日志服务器"
              and "=== SharePanel watchdog ===" in err
              and "did not make progress" in err)
        check("WD-02", ok,
              "exit=%s unified=%s diagnosis=%s" % (
                  proc.returncode,
                  bool(entry and entry.get("event") == "watchdog.timeout"),
                  "=== SharePanel watchdog ===" in err))

    total = len(results)
    passed = sum(1 for _, ok, _ in results if ok)
    print("SUMMARY: %d total, %d PASS, %d FAIL" % (total, passed, total - passed))
    return 0 if passed == total else 1


if __name__ == "__main__":
    raise SystemExit(main())
