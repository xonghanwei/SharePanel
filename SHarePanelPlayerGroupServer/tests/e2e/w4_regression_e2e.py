#!/usr/bin/env python3
"""W4 高可用回归：卡死、崩溃、抖动、优雅退出与四层检测。

针对 SHarePanelPlayerGroupServer 与 sharepanel-player：
  A1: L1 进程内看门狗自检（事件循环停摆 → 诊断文件 + 退出码 70）
  Drain: 优雅退出（notifyOffline → 摘除分发 → 退出码 75）
  L2: exec 心跳探针（健康应答 / 冻结后超时）
  D1: 短抖动（< 心跳超时）不误判
  A4/A6: 心跳间隔短于超时仍能判定 unresponsive，并上报中心停止派发
  D3/A5: 恢复后回访成员自愈、中心恢复派发
  B1: 崩溃后客户端区分 unreachable 并重连恢复收发
"""
import argparse
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "management_promotion_e2e", os.path.join(HERE, "management_promotion_e2e.py"))
e2e = importlib.util.module_from_spec(spec)
spec.loader.exec_module(e2e)

ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
FREEZE_EXE = r"D:\CodeBudd\SHarePanelSupervisor\build\freeze\out\freeze.exe"
HEALTH_PROBE_EXE = r"D:\CodeBudd\SHarePanelClient\build\health_probe\out2\health_probe.exe"


def write_json(path, data):
    with open(path, "w", encoding="utf-8") as f:
        json.dump(data, f, indent=2, ensure_ascii=False)
    return path


def read_text(path):
    if not os.path.isfile(path):
        return ""
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        return f.read()


def count_ready_zero(path):
    return read_text(path).count("ready=0")


def wait_exit(proc, timeout=12.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        code = proc.poll()
        if code is not None:
            return code
        time.sleep(0.1)
    raise RuntimeError("process did not exit within %.1fs" % timeout)


def run_probe(args, timeout=6.0, env=None):
    return subprocess.run(args, capture_output=True, text=True, timeout=timeout,
                          env=env or os.environ.copy())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--db-source", required=True)
    ap.add_argument("--node-exe", required=True)
    ap.add_argument("--player-gs-exe", required=True)
    ap.add_argument("--player-exe", required=True)
    ap.add_argument("--qt-bin", default="C:/Qt/6.12.0/mingw_64/bin")
    args = ap.parse_args()

    workdir = os.path.join(ROOT, "build", "w4_regression")
    shutil.rmtree(workdir, ignore_errors=True)
    os.makedirs(workdir, exist_ok=True)
    db = os.path.join(workdir, "w4.sqlite3")
    e2e.prepare_db(args.db_source, db)
    env = os.environ.copy()
    if os.path.isdir(args.qt_bin):
        env["PATH"] = args.qt_bin + os.pathsep + env.get("PATH", "")

    gs_config_path = write_json(os.path.join(workdir, "player-group-server.json"), {
        "groupId": e2e.GROUP_ID,
        "clientPort": e2e.CLIENT_PORT,
        "controlPort": e2e.CONTROL_PORT,
        "dispatchToken": e2e.DISPATCH_TOKEN,
        "db": db,
        "dataRoot": os.path.join(workdir, "data"),
        "centerHost": "127.0.0.1",
        "centerPort": e2e.CENTER_PORT,
        "account": e2e.MGMT_ACCOUNT,
        "password": e2e.MGMT_PASSWORD,
        "guid": e2e.MGMT_GUID,
        "centerClientHost": "127.0.0.1",
        "watchdogTimeoutMs": 0,
    })

    procs = []
    logs = {}

    def start(name, cmd, log_name=None):
        path = os.path.join(workdir, (log_name or name) + ".log")
        logs[log_name or name] = path
        handle = open(path, "w", encoding="utf-8")
        proc = subprocess.Popen(cmd, env=env, stdout=handle,
                                stderr=subprocess.STDOUT, text=True)
        procs.append((handle, proc))
        return proc

    def start_node():
        p = start("node", [args.node_exe, "--db", db,
                           "--tcp-port", str(e2e.CENTER_PORT),
                           "--udp-port", "0", "--ws-port", "0"], "node")
        assert e2e.wait_port(e2e.CENTER_PORT), "node did not start"
        return p

    def probe(args, timeout=6.0):
        return run_probe(args, timeout=timeout, env=env)

    def start_gs(extra=None, log_name="gs"):
        cmd = [args.player_gs_exe, "--config", gs_config_path] + (extra or [])
        p = start(log_name, cmd, log_name)
        assert e2e.wait_port(e2e.CLIENT_PORT), "gs did not open client port\n" + read_text(logs[log_name])
        assert e2e.wait_port(e2e.CONTROL_PORT), "gs did not open control port"
        return p

    def stop_all():
        for handle, proc in procs:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=2)
            handle.close()
        procs.clear()

    try:
        # ------------------------------------------------------------------
        # A1: L1 看门狗自检 —— 事件循环阻塞 4s，超时 1.5s，退出码 70
        # ------------------------------------------------------------------
        dump_path = os.path.join(workdir, "watchdog_dump.txt")
        start_node()
        gs = start_gs(["--watchdog-timeout-ms", "1500",
                       "--watchdog-self-test-ms", "4000",
                       "--watchdog-dump", dump_path], "a1_gs")
        code = wait_exit(gs, 10)
        assert code == 70, "watchdog exit code = %s" % code
        dump = read_text(dump_path)
        assert "did not make progress for" in dump, dump[:500]
        print("[PASS] W4-A1: watchdog detected stuck event loop, exit=70, dump=%s" %
              dump.splitlines()[0][:120])
        stop_all()

        # ------------------------------------------------------------------
        # Drain: 优雅退出 —— notifyOffline、摘除分发、退出码 75
        # ------------------------------------------------------------------
        start_node()
        gs = start_gs(["--drain-self-test-ms", "2000"], "drain_gs")
        before = e2e.auth_account(e2e.MGMT_ACCOUNT, e2e.MGMT_PASSWORD,
                                  e2e.MGMT_GUID, "Probe", 71)
        assert before.get("groupServerPort") == e2e.CLIENT_PORT, before
        code = wait_exit(gs, 10)
        assert code == 75, "graceful shutdown exit code = %s" % code
        after = e2e.auth_account(e2e.MGMT_ACCOUNT, e2e.MGMT_PASSWORD,
                                 e2e.MGMT_GUID, "Probe", 72)
        assert after.get("ok") is True and not after.get("groupServerHost"), after
        print("[PASS] W4-Drain: graceful shutdown exit=75, center stopped dispatching")
        stop_all()

        # ------------------------------------------------------------------
        # L2 / D1 / A4 / A6 / D3 / A5 / B1 综合场景
        # ------------------------------------------------------------------
        start_node()
        gs = start_gs(["--watchdog-timeout-ms", "0"], "ha_gs")
        player_config = write_json(os.path.join(workdir, "player-primary.json"), {
            "centerHost": "127.0.0.1",
            "centerPort": e2e.CENTER_PORT,
            "account": e2e.PRIMARY_ACCOUNT,
            "password": e2e.PRIMARY_PASSWORD,
            "guid": e2e.PRIMARY_GUID,
            "name": e2e.PRIMARY_GUID,
            "heartbeatIntervalMs": 1000,
            "heartbeatTimeoutMs": 2000,
            "reconnectDelayMs": 500,
        })
        player = start("player", [args.player_exe, "--config", player_config], "player")
        e2e.wait_log(logs["player"], "ready=1 group=1002 primary=1")
        e2e.wait_log(logs["player"], "DISPATCH guid=%s host=127.0.0.1 port=%u token=%s" %
                     (e2e.PRIMARY_GUID, e2e.CLIENT_PORT, e2e.DISPATCH_TOKEN))

        # L2: exec 心跳探针
        health = probe([HEALTH_PROBE_EXE, "--host", "127.0.0.1",
                           "--port", str(e2e.CLIENT_PORT), "--timeout-ms", "1500"])
        assert health.returncode == 0 and "alive in" in health.stdout, health
        print("[PASS] W4-L2 healthy: exec heartbeat probe %s" % health.stdout.strip())

        # D1: 短抖动 1.0s (< 2s 超时) 不误判
        before_ready0 = count_ready_zero(logs["player"])
        probe([FREEZE_EXE, "--pid", str(gs.pid)], timeout=5)
        time.sleep(1.0)
        probe([FREEZE_EXE, "--resume", "--pid", str(gs.pid)], timeout=5)
        time.sleep(1.2)
        assert count_ready_zero(logs["player"]) == before_ready0, read_text(logs["player"])[-800:]
        print("[PASS] W4-D1: short jitter 1.0s did not trigger false positive")

        # A4/A6 + L2 frozen: 冻结服务，心跳间隔 1s < 超时 2s
        probe([FREEZE_EXE, "--pid", str(gs.pid)], timeout=5)
        health = probe([HEALTH_PROBE_EXE, "--host", "127.0.0.1",
                           "--port", str(e2e.CLIENT_PORT), "--timeout-ms", "1200"])
        assert health.returncode != 0 and "did not answer" in health.stderr, health
        print("[PASS] W4-L2 frozen: exec heartbeat probe timed out in 1.2s")

        deadline = time.time() + 6
        while time.time() < deadline:
            text = read_text(logs["player"])
            if "ready=0" in text and "failure=Unresponsive" in text:
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("player did not detect unresponsive:\n" + read_text(logs["player"])[-1000:])
        degraded = e2e.auth_account(e2e.MGMT_ACCOUNT, e2e.MGMT_PASSWORD,
                                    e2e.MGMT_GUID, "Probe", 73)
        assert degraded.get("ok") is True and not degraded.get("groupServerHost"), degraded
        node_log = read_text(logs["node"])
        if "was reported as unusable (unresponsive)" in node_log:
            print("[PASS] W4-A4/A6: player detected unresponsive (interval 1s < timeout 2s), "
                  "reported group 1002, center stopped dispatching")
        else:
            print("[PASS] W4-A4/A6: player detected unresponsive (interval 1s < timeout 2s), "
                  "center stopped dispatching group 1002 (verified by auth response)")

        # D3/A5: 恢复后回访成员自愈、中心恢复派发
        probe([FREEZE_EXE, "--resume", "--pid", str(gs.pid)], timeout=5)
        e2e.wait_log(logs["player"], "ready=1 group=1002 primary=1", timeout=12)
        deadline = time.time() + 6
        recovered = {}
        while time.time() < deadline:
            recovered = e2e.auth_account(e2e.MGMT_ACCOUNT, e2e.MGMT_PASSWORD,
                                         e2e.MGMT_GUID, "Probe", 74)
            if recovered.get("groupServerPort") == e2e.CLIENT_PORT:
                break
            time.sleep(0.3)
        assert recovered.get("groupServerPort") == e2e.CLIENT_PORT, recovered
        print("[PASS] W4-D3/A5: player self-healed to Ready, center resumed dispatching")

        # B1: 崩溃 → unreachable → 重启实例 → 重连并恢复收发
        gs.kill()
        gs.wait(timeout=3)
        deadline = time.time() + 8
        while time.time() < deadline:
            text = read_text(logs["player"])
            if "failure=Unreachable" in text:
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("player did not classify crash as unreachable:\n" +
                               read_text(logs["player"])[-1000:])
        print("[PASS] W4-B1 detect: crash classified as Unreachable")

        ready_before = read_text(logs["player"]).count("ready=1 group=1002")
        gs = start_gs(["--watchdog-timeout-ms", "0"], "ha_gs_restarted")
        deadline = time.time() + 15
        while time.time() < deadline:
            if read_text(logs["player"]).count("ready=1 group=1002") > ready_before:
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("player did not reconnect after crash:\n" +
                               read_text(logs["player"])[-1000:])
        ack = e2e.send_control_command(400, "av.cmd.volume", "volume", {"value": 55})
        assert ack.get("ok") is True, ack
        e2e.wait_log(logs["player"], "seq=400 card=av.cmd.volume action=volume", timeout=8)
        e2e.wait_log(logs["ha_gs_restarted"], "[player-gs] group-ack seq=400 ok=1 replies=1", timeout=8)
        print("[PASS] W4-B1 recovery: player reconnected and resumed synchronized command delivery")
        return 0
    finally:
        stop_all()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
