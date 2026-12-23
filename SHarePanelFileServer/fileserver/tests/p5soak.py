#!/usr/bin/env python3
"""P5 压测：20 并发长跑 + 资源采样 + 中断续传校验。

用法：
  python fileserver/tests/p5soak.py --minutes 1 --workers 20     # 冒烟
  python fileserver/tests/p5soak.py --minutes 30 --workers 20    # §12.4 验收

拓扑：单个 FileServer 常驻服务端（默认 16 入站 + 4 出站线程预算），
20 个 worker 进程循环推送/拉取；超过入站上限的连接被 busy 拒绝并按客户端
重试策略恢复，因此 20 并发同时验证了准入控制。压测期间周期性强杀一个
正在推送的客户端，随后重跑同一文件，校验 .part.meta 的 verified 与实际
续传 offset 一致，最终所有文件 SHA-256 与源一致。

只依赖 Python 标准库。服务端日志写入工作目录文件，避免未读取的管道把
工作线程阻塞在日志上（开发文档 §14 第 8 条）。
"""

import argparse
import ctypes
import hashlib
import json
import os
import random
import re
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SERVER_EXE = os.path.join(ROOT, "bin", "FileServer.exe")

MIB = 1024 * 1024
KIB = 1024
DEFAULT_CHUNK = 64 * KIB
BATCH_TASKS = 8

SUMMARY_RE = re.compile(
    r"\[SUMMARY\] tasks=(\d+) ok=(\d+) failed=(\d+) skipped=(\d+) bytes=(\d+) "
    r"elapsed=([\d.]+)s exit=(\d+)"
)
FILE_DONE_RE = re.compile(
    r"\[FILE_DONE\] sid=(\S+) op=(push|pull) file=(\S+) size=(\d+) "
    r"status=(ok|failed|skipped)(?: sha256=([0-9a-fA-F]{64}))?(?: code=(\S+))?"
)
OFFSET_RE = re.compile(r"续传决策：offset=(\d+)")

# 负载大小循环：平均约 180 KiB，避免 30 分钟长跑写爆临时盘。
SIZES = [48 * KIB, 64 * KIB, 96 * KIB, 128 * KIB, 192 * KIB, 256 * KIB, 512 * KIB]
BIG_SIZE = MIB
BASE_BLOB = os.urandom(MIB)


# ------------------------------------------------------------------ 通用工具
def log(msg):
    print("[soak %s] %s" % (time.strftime("%H:%M:%S"), msg), flush=True)


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path, block=1 << 20):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for piece in iter(lambda: handle.read(block), b""):
            digest.update(piece)
    return digest.hexdigest()


def write_file(path, data):
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(data)


def remove_if_exists(path):
    try:
        os.remove(path)
    except OSError:
        pass


def read_text(path):
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        return handle.read()


def wait_log(path, needle, timeout):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if needle in read_text(path):
                return True
        except OSError:
            pass
        time.sleep(0.05)
    return False


def free_port():
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.bind(("127.0.0.1", 0))
    port = sock.getsockname()[1]
    sock.close()
    return port


def make_payload(seq, size):
    """唯一内容：16 字节头 + 公共随机块（按需重复），避免重复生成大块随机数。"""
    header = struct.pack("<Q", seq) + os.urandom(8)
    if size <= len(header):
        return header[:size]
    remaining = size - len(header)
    repeats = (remaining + len(BASE_BLOB) - 1) // len(BASE_BLOB)
    return header + (BASE_BLOB * repeats)[:remaining]


def pick_size(seq):
    if seq % 11 == 0:
        return BIG_SIZE
    return SIZES[seq % len(SIZES)]


# ------------------------------------------------------------------ 资源采样
_WIN_API = {}

if os.name == "nt":
    class _ProcessMemoryCountersEx(ctypes.Structure):
        _fields_ = [
            ("cb", ctypes.c_ulong),
            ("PageFaultCount", ctypes.c_ulong),
            ("PeakWorkingSetSize", ctypes.c_size_t),
            ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
            ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t),
            ("PeakPagefileUsage", ctypes.c_size_t),
            ("PrivateUsage", ctypes.c_size_t),
        ]

    class _ThreadEntry32(ctypes.Structure):
        _fields_ = [
            ("dwSize", ctypes.c_ulong),
            ("cntUsage", ctypes.c_ulong),
            ("th32ThreadID", ctypes.c_ulong),
            ("th32OwnerProcessID", ctypes.c_ulong),
            ("tpBasePri", ctypes.c_long),
            ("tpDeltaPri", ctypes.c_long),
            ("dwFlags", ctypes.c_ulong),
        ]


def _win_api():
    if _WIN_API:
        return _WIN_API
    from ctypes import wintypes

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    psapi = ctypes.WinDLL("psapi", use_last_error=True)

    kernel32.OpenProcess.restype = ctypes.c_void_p
    kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    kernel32.GetProcessHandleCount.argtypes = [ctypes.c_void_p,
                                               ctypes.POINTER(wintypes.DWORD)]
    kernel32.GetProcessHandleCount.restype = wintypes.BOOL
    psapi.GetProcessMemoryInfo.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                           wintypes.DWORD]
    psapi.GetProcessMemoryInfo.restype = wintypes.BOOL
    kernel32.CreateToolhelp32Snapshot.restype = ctypes.c_void_p
    kernel32.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
    kernel32.Thread32First.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    kernel32.Thread32Next.argtypes = [ctypes.c_void_p, ctypes.c_void_p]

    _WIN_API.update(kernel32=kernel32, psapi=psapi, wintypes=wintypes)
    return _WIN_API


def _count_threads_windows(pid):
    api = _win_api()
    kernel32 = api["kernel32"]
    snapshot = kernel32.CreateToolhelp32Snapshot(0x00000004, 0)  # TH32CS_SNAPTHREAD
    if not snapshot or snapshot == ctypes.c_void_p(-1).value:
        return None
    total = 0
    try:
        entry = _ThreadEntry32()
        entry.dwSize = ctypes.sizeof(_ThreadEntry32)
        ok = kernel32.Thread32First(snapshot, ctypes.byref(entry))
        while ok:
            if entry.th32OwnerProcessID == pid:
                total += 1
            ok = kernel32.Thread32Next(snapshot, ctypes.byref(entry))
    finally:
        kernel32.CloseHandle(snapshot)
    return total


def _sample_windows(pid):
    api = _win_api()
    kernel32 = api["kernel32"]
    psapi = api["psapi"]
    wintypes = api["wintypes"]

    handle = kernel32.OpenProcess(0x0400 | 0x0010 | 0x1000, False, pid)
    if not handle:
        handle = kernel32.OpenProcess(0x1000, False, pid)
    if not handle:
        return None
    try:
        counters = _ProcessMemoryCountersEx()
        counters.cb = ctypes.sizeof(_ProcessMemoryCountersEx)
        if not psapi.GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
            return None
        count = wintypes.DWORD(0)
        handles = None
        if kernel32.GetProcessHandleCount(handle, ctypes.byref(count)):
            handles = int(count.value)
        return {
            "rss_mb": counters.WorkingSetSize / float(MIB),
            "private_mb": counters.PrivateUsage / float(MIB),
            "handles": handles,
            "threads": _count_threads_windows(pid),
        }
    finally:
        kernel32.CloseHandle(handle)


def _sample_posix(pid):
    rss_kb = None
    threads = None
    try:
        with open("/proc/%d/status" % pid, "r", encoding="utf-8") as handle:
            for line in handle:
                if line.startswith("VmRSS:"):
                    rss_kb = int(line.split()[1])
                elif line.startswith("Threads:"):
                    threads = int(line.split()[1])
        handles = len(os.listdir("/proc/%d/fd" % pid))
    except OSError:
        return None
    if rss_kb is None:
        return None
    return {
        "rss_mb": rss_kb / 1024.0,
        "private_mb": None,
        "handles": handles,
        "threads": threads,
    }


def sample_process(pid):
    if os.name == "nt":
        return _sample_windows(pid)
    return _sample_posix(pid)


# ------------------------------------------------------------------ 进程编排
def server_args(port, store, chunk, max_threads=20, max_inbound=16, max_outbound=4):
    return [SERVER_EXE, "--listen-port", str(port), "--listen-address", "127.0.0.1",
            "--store-dir", store, "--max-threads", str(max_threads),
            "--max-inbound", str(max_inbound), "--max-outbound", str(max_outbound),
            "--timeout", "30", "--chunk", str(chunk), "--drain", "5"]


def start_server(port, store, log_path, chunk):
    os.makedirs(store, exist_ok=True)
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    handle = open(log_path, "wb")
    proc = subprocess.Popen(server_args(port, store, chunk), stdout=handle,
                            stderr=subprocess.STDOUT, creationflags=flags)
    if not wait_log(log_path, "启动：监听", 25.0):
        stop_process(proc)
        raise RuntimeError("服务端未就绪，日志：%s" % log_path)
    # 保持文件句柄存活到进程结束，避免父进程关闭导致子进程写入失败。
    proc._soak_log = handle
    return proc


def stop_process(proc):
    if proc is None or proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def graceful_stop(proc):
    if proc is None or proc.poll() is not None:
        return
    if os.name == "nt":
        try:
            proc.send_signal(signal.CTRL_BREAK_EVENT)
        except (AttributeError, OSError):
            proc.terminate()
    else:
        proc.send_signal(signal.SIGINT)
    try:
        proc.wait(timeout=40)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def client_args(port, store, chunk, tasks):
    return [SERVER_EXE, "--listen-port", "0", "--host", "127.0.0.1",
            "--port", str(port), "--store-dir", store, "--max-outbound", "1",
            "--timeout", "30", "--chunk", str(chunk)] + list(tasks)


def run_client(port, store, chunk, tasks, timeout=240):
    return subprocess.run(client_args(port, store, chunk, tasks),
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, encoding="utf-8", errors="replace",
                          timeout=timeout)


# ------------------------------------------------------------------ 压测上下文
class Context:
    def __init__(self, args, port, server_store, client_root):
        self.args = args
        self.port = port
        self.server_store = server_store
        self.client_root = client_root
        self.stop = threading.Event()
        self.gate = threading.Event()
        self.gate.set()
        self.lock = threading.Lock()
        self.push_expect = {}
        self.pull_expect = {}
        self.active_clients = 0
        self.peak_clients = 0
        self.tasks_ok = 0
        self.batches_ok = 0
        self.busy_retries = 0
        self.busy_exhausted = 0
        self.hard_failures = []
        self.verify_errors = []
        self.chaos = {"events": 0, "interrupted": 0, "resumed": 0, "verified": 0,
                      "missed": 0, "failures": []}

    def note_failure(self, where, detail):
        with self.lock:
            self.hard_failures.append({"where": where, "detail": detail})
        log("失败 %s：%s" % (where, detail[:400]))

    def enter_client(self):
        with self.lock:
            self.active_clients += 1
            self.peak_clients = max(self.peak_clients, self.active_clients)

    def leave_client(self):
        with self.lock:
            self.active_clients -= 1


def run_batch(ctx, tasks, count, label, prepare=None):
    """执行一批任务；busy 属于准入控制的正常结果，按客户端重试并随后补齐。

    prepare 在每次尝试前调用：拉取重试时需要先清掉上一轮已落盘的本地文件，
    否则会命中本地 exists 而不是继续等待准入。
    """
    last_output = ""
    for attempt in range(4):
        if prepare is not None:
            prepare()
        ctx.enter_client()
        try:
            proc = run_client(ctx.port, ctx.client_root, ctx.args.chunk, tasks)
        except subprocess.TimeoutExpired:
            ctx.note_failure(label, "客户端超时")
            return False
        finally:
            ctx.leave_client()
        last_output = proc.stdout or ""
        if proc.returncode == 0:
            with ctx.lock:
                ctx.tasks_ok += count
                ctx.batches_ok += 1
            return True
        if "busy" in last_output or "入站已满" in last_output:
            with ctx.lock:
                ctx.busy_retries += 1
            time.sleep(0.3 + random.random())
            continue
        ctx.note_failure(label, "退出码 %d；%s" % (proc.returncode, last_output[-400:]))
        return False
    with ctx.lock:
        ctx.busy_exhausted += 1
    log("%s 连续 busy，跳过该批（准入控制生效）" % label)
    return False


# ------------------------------------------------------------------ worker
def push_worker(idx, ctx):
    local_dir = os.path.join(ctx.client_root, "push%02d" % idx)
    os.makedirs(local_dir, exist_ok=True)
    seq = idx * 100000
    while not ctx.stop.is_set():
        ctx.gate.wait(5.0)
        if ctx.stop.is_set():
            break
        seq += 1
        tasks = ["--overwrite"]
        expects = {}
        for slot in range(BATCH_TASKS):
            size = pick_size(seq + slot)
            data = make_payload(seq + slot, size)
            local = os.path.join(local_dir, "slot%d.bin" % slot)
            write_file(local, data)
            remote = "w%02d-%d.bin" % (idx, slot)
            tasks += ["--send", "%s=%s" % (local, remote)]
            expects[remote] = sha256_bytes(data)
        if not run_batch(ctx, tasks, BATCH_TASKS, "push#%02d" % idx):
            continue
        with ctx.lock:
            ctx.push_expect.update(expects)
        ctx.stop.wait(ctx.args.pace)


def pull_worker(idx, ctx):
    local_dir = os.path.join(ctx.client_root, "pull%02d" % idx)
    os.makedirs(local_dir, exist_ok=True)
    seq = idx * 100000
    while not ctx.stop.is_set():
        ctx.gate.wait(5.0)
        if ctx.stop.is_set():
            break
        seq += 1
        tasks = []
        expects = {}
        locals_ = []
        for slot in range(BATCH_TASKS):
            remote = "p%02d-%d.bin" % (idx, slot)
            local = os.path.join(local_dir, "slot%d.bin" % slot)
            size = pick_size(seq + slot)
            data = make_payload(seq + slot, size)
            write_file(os.path.join(ctx.server_store, remote), data)
            locals_.append(local)
            tasks += ["--pull", "%s=%s" % (remote, local)]
            expects[local] = sha256_bytes(data)

        def prepare(paths=locals_):
            for path in paths:
                for suffix in ("", ".part", ".part.meta"):
                    remove_if_exists(path + suffix)

        if not run_batch(ctx, tasks, BATCH_TASKS, "pull#%02d" % idx, prepare):
            continue
        with ctx.lock:
            ctx.pull_expect.update(expects)
        ctx.stop.wait(ctx.args.pace)


def chaos_loop(ctx):
    """周期性强杀正在推送的客户端，验证 .part.meta 与续传 offset 一致。"""
    interval = ctx.args.chaos_interval
    size_mb = ctx.args.chaos_size_mb
    if interval <= 0 or size_mb <= 0:
        return
    time.sleep(3.0)
    event = 0
    while not ctx.stop.is_set():
        # 收尾前 90 秒不再发起新注入：一次注入需要「传输→强杀→续传校验」的完整窗口，
        # 否则续传会撞上压测收尾的 busy 洪峰，把编排问题误判成产品缺陷。
        remaining = ctx.started_at + ctx.args.minutes * 60.0 - time.time()
        if remaining < 90.0:
            break
        event += 1
        try:
            chaos_event(ctx, event)
        except Exception as exc:  # 单次注入失败不应终止整轮压测
            with ctx.lock:
                ctx.chaos["failures"].append({"event": event, "error": repr(exc)})
            log("chaos#%02d 注入异常：%r" % (event, exc))
        ctx.stop.wait(interval)


def chaos_event(ctx, event):
    size_mb = ctx.args.chaos_size_mb
    size_bytes = size_mb * MIB
    remote = "chaos-%d.bin" % (event % 4)
    data = make_payload(900000 + event, size_bytes)
    local = os.path.join(ctx.client_root, "chaos", "chaos-%d.bin" % (event % 4))
    write_file(local, data)
    part = os.path.join(ctx.server_store, remote + ".part")
    expect_sha = sha256_bytes(data)
    # 服务端每 16 MiB 或 2 s 落一次 meta；保留 8 MiB 余量，确保 meta 已被刷新。
    threshold = max(2 * MIB, size_bytes - 8 * MIB)
    label = "chaos#%02d" % event
    with ctx.lock:
        ctx.chaos["events"] += 1

    log_path = os.path.join(ctx.client_root, "chaos", "chaos-%d.log" % event)
    os.makedirs(os.path.dirname(log_path), exist_ok=True)
    handle = open(log_path, "wb")
    killed = None
    interrupted = False
    # 关闸让 worker 暂停发起新批次，等在途会话结束，保证注入客户端能拿到准入槽位。
    ctx.gate.clear()
    try:
        time.sleep(1.0)
        ctx.enter_client()
        try:
            killed = subprocess.Popen(
                client_args(ctx.port, ctx.client_root, ctx.args.chunk,
                            ["--send", "%s=%s" % (local, remote), "--overwrite",
                             "--retries", "10"]),
                stdout=handle, stderr=subprocess.STDOUT)
            deadline = time.time() + 20.0
            while time.time() < deadline:
                if killed.poll() is not None:
                    break
                try:
                    written = os.path.getsize(part)
                except OSError:
                    written = 0
                if written >= threshold:
                    interrupted = True
                    break
                time.sleep(0.005)
            if killed.poll() is None:
                killed.kill()
            killed.wait()
        finally:
            ctx.leave_client()
    finally:
        handle.close()
        ctx.gate.set()

    with ctx.lock:
        if interrupted:
            ctx.chaos["interrupted"] += 1
        else:
            ctx.chaos["missed"] += 1
    if not interrupted:
        log("%s 未捕获中断窗口（传输过快），跳过" % label)
        return

    verified = 0
    time.sleep(0.5)  # 等服务端会话收尾、meta 落盘
    try:
        with open(part + ".meta", "r", encoding="utf-8") as meta_file:
            verified = int(json.load(meta_file).get("verified", 0))
    except (OSError, ValueError, TypeError):
        verified = -1

    proc = run_client(ctx.port, ctx.client_root, ctx.args.chunk,
                      ["--send", "%s=%s" % (local, remote), "--overwrite",
                       "--retries", "10"])
    output = proc.stdout or ""
    match = OFFSET_RE.search(output)
    offset = int(match.group(1)) if match else -1
    final = os.path.join(ctx.server_store, remote)
    ok_sha = os.path.exists(final) and sha256_file(final) == expect_sha
    resumed = offset > 0 and (verified < 0 or offset == verified)
    with ctx.lock:
        if resumed:
            ctx.chaos["resumed"] += 1
        if ok_sha and proc.returncode == 0:
            ctx.chaos["verified"] += 1
    if not (resumed and ok_sha and proc.returncode == 0):
        with ctx.lock:
            ctx.chaos["failures"].append(
                {"event": event, "verified": verified, "offset": offset,
                 "rc": proc.returncode, "sha_ok": ok_sha,
                 "tail": output[-300:]})
        log("%s 校验失败 verified=%s offset=%s rc=%s sha_ok=%s"
            % (label, verified, offset, proc.returncode, ok_sha))


# ------------------------------------------------------------------ 采样与统计
def sampler_loop(ctx, pid, interval, samples):
    while not ctx.stop.is_set():
        snap = sample_process(pid)
        if snap is None:
            break
        snap["t"] = round(time.time() - ctx.started_at, 1)
        samples.append(snap)
        ctx.stop.wait(interval)


def segment(values):
    n = len(values)
    if n == 0:
        return None
    skip = 1 if n >= 4 else 0
    usable = values[skip:]
    k = max(1, len(usable) // 5)
    head = usable[:k]
    tail = usable[-k:]
    return {
        "n": n,
        "baseline_mean": statistics.mean(head),
        "baseline_max": max(head),
        "tail_mean": statistics.mean(tail),
        "tail_max": max(tail),
        "min": min(values),
        "max": max(values),
    }


def parse_server_log(path):
    text = read_text(path)
    counts = {"ok": 0, "failed": 0, "skipped": 0}
    malformed = 0
    for line in text.splitlines():
        if "[FILE_DONE]" not in line:
            continue
        match = FILE_DONE_RE.search(line)
        if match:
            counts[match.group(5)] += 1
        else:
            malformed += 1
    summary = SUMMARY_RE.search(text)
    return {
        "file_done": counts,
        "malformed_file_done": malformed,
        "busy_rejects": text.count("入站已满"),
        "summary": summary.group(0) if summary else None,
        "summary_values": dict(zip(
            ["tasks", "ok", "failed", "skipped", "bytes", "elapsed", "exit"],
            summary.groups())) if summary else None,
    }


def evaluate(ctx, samples, server_info, elapsed):
    checks = []

    def check(name, ok, detail):
        checks.append({"name": name, "ok": bool(ok), "detail": detail})
        log(("PASS " if ok else "FAIL ") + name + "  -> " + detail)

    rss = [s["rss_mb"] for s in samples]
    threads = [s["threads"] for s in samples if s.get("threads")]
    handles = [s["handles"] for s in samples if s.get("handles")]

    rss_stats = segment(rss)
    thread_stats = segment(threads)
    handle_stats = segment(handles)

    if rss_stats:
        limit = rss_stats["baseline_mean"] * 1.5 + 32.0
        check("RSS 末段不显著高于基线",
              rss_stats["tail_mean"] <= limit,
              "baseline=%.1fMiB tail=%.1fMiB limit=%.1fMiB max=%.1fMiB"
              % (rss_stats["baseline_mean"], rss_stats["tail_mean"], limit,
                 rss_stats["max"]))
    else:
        check("RSS 末段不显著高于基线", False, "无采样数据")

    max_threads = ctx.args.max_threads
    if thread_stats:
        check("线程数不超过上限+8",
              thread_stats["max"] <= max_threads + 8,
              "max=%d 上限=%d" % (thread_stats["max"], max_threads + 8))
        check("线程数不随时间增长",
              thread_stats["tail_max"] <= thread_stats["baseline_max"] + 4,
              "baseline_max=%d tail_max=%d"
              % (thread_stats["baseline_max"], thread_stats["tail_max"]))
        need = min(ctx.args.workers, 8)
        check("线程数达到并发水位",
              thread_stats["max"] >= need,
              "max=%d 期望>=%d" % (thread_stats["max"], need))
    else:
        check("线程数不超过上限+8", False, "无采样数据")

    if handle_stats:
        check("句柄数无泄漏",
              handle_stats["tail_mean"] <= handle_stats["baseline_mean"] + 200,
              "baseline=%.0f tail=%.0f max=%d"
              % (handle_stats["baseline_mean"], handle_stats["tail_mean"],
                 handle_stats["max"]))
    else:
        check("句柄数无泄漏", False, "无采样数据")

    check("无硬失败", not ctx.hard_failures,
          "hard_failures=%d" % len(ctx.hard_failures))
    check("最终文件 SHA-256 全部一致", not ctx.verify_errors,
          "verify_errors=%d" % len(ctx.verify_errors))

    floor = max(20, int(60 * elapsed / 60.0))
    check("吞吐达到最低水位", ctx.tasks_ok >= floor,
          "tasks_ok=%d 期望>=%d" % (ctx.tasks_ok, floor))

    check("并发客户端达到水位",
          ctx.peak_clients >= min(ctx.args.workers, 8),
          "peak=%d workers=%d" % (ctx.peak_clients, ctx.args.workers))

    chaos = ctx.chaos
    chaos_ok = (not chaos["failures"]) and (
        chaos["events"] == 0
        or (chaos["resumed"] >= 1 and chaos["verified"] == chaos["interrupted"]))
    check("中断后续传 SHA-256 一致", chaos_ok,
          "events=%d interrupted=%d resumed=%d verified=%d missed=%d failures=%d"
          % (chaos["events"], chaos["interrupted"], chaos["resumed"],
             chaos["verified"], chaos["missed"], len(chaos["failures"])))

    check("服务端日志可被稳定解析",
          server_info["malformed_file_done"] == 0
          and server_info["summary_values"] is not None
          and server_info["summary_values"].get("exit") == "0",
          "malformed=%d summary=%s"
          % (server_info["malformed_file_done"], server_info["summary"]))

    return checks, {"rss": rss_stats, "threads": thread_stats, "handles": handle_stats}


def verify_final(ctx):
    errors = []
    with ctx.lock:
        push_expect = dict(ctx.push_expect)
        pull_expect = dict(ctx.pull_expect)
    for remote, expect in push_expect.items():
        path = os.path.join(ctx.server_store, remote)
        if not os.path.exists(path):
            errors.append({"file": remote, "why": "missing"})
        elif sha256_file(path) != expect:
            errors.append({"file": remote, "why": "sha256"})
    for local, expect in pull_expect.items():
        if not os.path.exists(local):
            errors.append({"file": local, "why": "missing"})
        elif sha256_file(local) != expect:
            errors.append({"file": local, "why": "sha256"})
    ctx.verify_errors = errors
    return errors


# ------------------------------------------------------------------ 主流程
def parse_args():
    parser = argparse.ArgumentParser(description="FileServer P5 压测")
    parser.add_argument("--minutes", type=float, default=30.0, help="运行时长（分钟）")
    parser.add_argument("--workers", type=int, default=20, help="并发 worker 数")
    parser.add_argument("--interval", type=float, default=10.0, help="资源采样间隔（秒）")
    parser.add_argument("--pace", type=float, default=0.25, help="每批之间的间隔（秒）")
    parser.add_argument("--chunk", type=int, default=DEFAULT_CHUNK, help="数据帧大小")
    parser.add_argument("--chaos-interval", type=float, default=60.0,
                        help="中断注入间隔（秒），0 关闭")
    parser.add_argument("--chaos-size-mb", type=int, default=32, help="中断注入文件大小")
    parser.add_argument("--max-threads", type=int, default=20)
    parser.add_argument("--max-inbound", type=int, default=16)
    parser.add_argument("--max-outbound", type=int, default=4)
    parser.add_argument("--work-dir", default=None, help="工作目录（默认临时目录）")
    return parser.parse_args()


def main():
    args = parse_args()
    work = args.work_dir or tempfile.mkdtemp(prefix="p5soak-")
    os.makedirs(work, exist_ok=True)
    server_store = os.path.join(work, "server-store")
    client_root = os.path.join(work, "clients")
    server_log = os.path.join(work, "server.log")
    os.makedirs(client_root, exist_ok=True)

    port = free_port()
    ctx = Context(args, port, server_store, client_root)
    ctx.started_at = time.time()
    log("工作目录 %s" % work)
    log("启动服务端 port=%d workers=%d 时长=%.1f 分钟"
        % (port, args.workers, args.minutes))

    server = None
    samples = []
    sampler = None
    workers = []
    chaos = None
    try:
        server = start_server(port, server_store, server_log, args.chunk)
        sampler = threading.Thread(target=sampler_loop,
                                   args=(ctx, server.pid, args.interval, samples),
                                   daemon=True)
        sampler.start()

        for idx in range(args.workers):
            kind = push_worker if idx % 2 == 0 else pull_worker
            thread = threading.Thread(target=kind, args=(idx, ctx), daemon=True)
            thread.start()
            workers.append(thread)
        chaos = threading.Thread(target=chaos_loop, args=(ctx,), daemon=True)
        chaos.start()

        deadline = ctx.started_at + args.minutes * 60.0
        next_report = ctx.started_at + 30.0
        while time.time() < deadline:
            time.sleep(min(1.0, max(0.05, deadline - time.time())))
            if time.time() >= next_report:
                next_report += 30.0
                with ctx.lock:
                    log("进度 t=%.0fs 批次=%d 任务=%d busy重试=%d 峰值并发=%d"
                        % (time.time() - ctx.started_at, ctx.batches_ok,
                           ctx.tasks_ok, ctx.busy_retries, ctx.peak_clients))
    except KeyboardInterrupt:
        log("收到中断，提前收尾")
    finally:
        ctx.stop.set()
        for thread in workers:
            thread.join(timeout=120)
        if chaos is not None:
            chaos.join(timeout=120)
        if sampler is not None:
            sampler.join(timeout=args.interval + 5)

    elapsed = time.time() - ctx.started_at
    log("worker 结束，开始最终校验（%.0fs）" % elapsed)
    time.sleep(1.0)
    errors = verify_final(ctx)
    if errors:
        log("最终校验失败 %d 项，前三：%s" % (len(errors), errors[:3]))

    if server is not None:
        graceful_stop(server)
        wait_log(server_log, "[SUMMARY]", 15.0)
        handle = getattr(server, "_soak_log", None)
        if handle is not None:
            handle.close()

    server_info = parse_server_log(server_log)
    log("服务端：%s" % (server_info["summary"] or "(缺少 SUMMARY)"))
    log("服务端会话：ok=%d failed=%d skipped=%d busy拒绝=%d"
        % (server_info["file_done"]["ok"], server_info["file_done"]["failed"],
           server_info["file_done"]["skipped"], server_info["busy_rejects"]))

    checks, stats = evaluate(ctx, samples, server_info, elapsed)

    report = {
        "config": vars(args),
        "work_dir": work,
        "elapsed_secs": round(elapsed, 1),
        "peak_clients": ctx.peak_clients,
        "tasks_ok": ctx.tasks_ok,
        "batches_ok": ctx.batches_ok,
        "busy_retries": ctx.busy_retries,
        "busy_exhausted": ctx.busy_exhausted,
        "hard_failures": ctx.hard_failures,
        "verify_errors": ctx.verify_errors[:50],
        "chaos": ctx.chaos,
        "server": server_info,
        "stats": stats,
        "samples": samples,
        "checks": checks,
        "passed": all(item["ok"] for item in checks),
    }
    report_path = os.path.join(work, "report.json")
    with open(report_path, "w", encoding="utf-8") as handle:
        json.dump(report, handle, ensure_ascii=False, indent=2)

    log("报告 %s" % report_path)
    if report["passed"]:
        log("P5 SOAK PASS（%.1f 分钟，%d 并发，任务 %d）"
            % (args.minutes, args.workers, ctx.tasks_ok))
        return 0
    failed = [item["name"] for item in checks if not item["ok"]]
    log("P5 SOAK FAIL：%s" % "；".join(failed))
    return 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception:
        traceback.print_exc()
        sys.exit(2)
