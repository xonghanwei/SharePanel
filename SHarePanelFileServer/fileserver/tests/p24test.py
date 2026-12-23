#!/usr/bin/env python3
"""P24：云端中转服务集成测试。

覆盖：
  1. 隧道鉴权（hello/auth/ready）、错误 mac 被拒
  2. 通道配对与双向字节透传（含并发多通道）
  3. 目标离线 → open_err target_offline
  4. epoch 抢占（同 SN 重复上线，旧连接收到 superseded）
  5. 离线暂存：申请上传 / 分片 / 位图续传 / commit / 目标节点下载 / 删除
  6. /healthz、/metrics、管理接口 /admin/nodes

仅依赖 Python 标准库与 FileServerCloud 可执行文件。
"""

import hashlib
import hmac
import http.client
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BIN = os.path.join(ROOT, "bin", "FileServerCloud.exe")
if not os.path.exists(BIN):
    BIN = os.path.join(ROOT, "bin", "FileServerCloud")

TUNNEL_PORT = 9710
SPOOL_PORT = 9711
ADMIN_PORT = 9712

SN_A = "FS-20261212-A1B2C3"
SN_B = "FS-20261212-D4E5F6"
SN_C = "FS-20261212-A7B8C9"

PASS = 0
FAIL = 0


def check(name, condition, detail=""):
    global PASS, FAIL
    if condition:
        PASS += 1
        print("  [PASS] %s" % name)
    else:
        FAIL += 1
        print("  [FAIL] %s %s" % (name, detail))


def crc_hex(data):
    return "%08x" % (zlib.crc32(data) & 0xFFFFFFFF)


class NodeStub:
    def __init__(self, sn, token, port=TUNNEL_PORT):
        self.sn = sn
        self.token = token
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=15)
        self.buf = b""
        self.pending = []

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def send(self, header, payload=b""):
        line = json.dumps(header, separators=(",", ":")).encode("utf-8") + b"\n" + payload
        self.sock.sendall(line)

    def _fill(self, deadline):
        remaining = deadline - time.time()
        if remaining <= 0:
            raise TimeoutError("等待帧超时")
        self.sock.settimeout(remaining)
        chunk = self.sock.recv(65536)
        if not chunk:
            raise ConnectionError("云端关闭了连接")
        self.buf += chunk

    def recv(self, timeout=15):
        deadline = time.time() + timeout
        while b"\n" not in self.buf:
            self._fill(deadline)
        newline = self.buf.index(b"\n")
        header = json.loads(self.buf[:newline].decode("utf-8"))
        length = int(header.get("len", 0))
        while len(self.buf) < newline + 1 + length:
            self._fill(deadline)
        payload = self.buf[newline + 1:newline + 1 + length]
        self.buf = self.buf[newline + 1 + length:]
        if payload:
            expect = header.get("crc", "")
            if expect.lower() != crc_hex(payload):
                raise ValueError("数据帧 CRC32 不一致")
        return header, payload

    def wait_for(self, ftype, cid=None, timeout=15):
        for index, (header, payload) in enumerate(self.pending):
            if header.get("t") == ftype and (cid is None or header.get("cid") == cid):
                self.pending.pop(index)
                return header, payload
        deadline = time.time() + timeout
        while time.time() < deadline:
            header, payload = self.recv(deadline - time.time())
            if header.get("t") == ftype and (cid is None or header.get("cid") == cid):
                return header, payload
            self.pending.append((header, payload))
        raise TimeoutError("等待帧 %s(cid=%s) 超时" % (ftype, cid))

    def handshake(self):
        self.send({"t": "hello", "sn": self.sn, "name": self.sn, "ver": "fsrelay/1",
                   "caps": ["relay", "spool"]})
        challenge, _ = self.wait_for("auth")
        mac = hmac.new(self.token.encode(), ("fsrelay1:%s:%s:%s" % (
            self.sn, challenge["nonce"], challenge["ts"])).encode(), hashlib.sha256).hexdigest()
        self.send({"t": "auth", "mac": mac, "ts": challenge["ts"]})
        ready, _ = self.wait_for("ready")
        return ready


class Cloud:
    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix="fscloud-p24-")
        self.proc = None
        self.tokens = {}

    def cli(self, *args):
        result = subprocess.run([BIN, "--data-dir", self.dir] + list(args),
                                capture_output=True, text=True, timeout=60)
        return result

    def register(self, sn):
        result = self.cli("--add-node", sn, "--name", "测试" + sn[-4:])
        if result.returncode != 0:
            raise RuntimeError("登记节点失败：%s" % result.stderr)
        text = result.stdout
        marker = "："
        token = text[text.rindex(marker) + len(marker):].strip()
        self.tokens[sn] = token
        return token

    def start(self):
        log_path = os.path.join(self.dir, "cloud.log")
        self.log = open(log_path, "wb")
        self.proc = subprocess.Popen(
            [BIN, "--data-dir", self.dir, "--allow-plaintext", "--allow-all", "--presence",
             "--tunnel-port", str(TUNNEL_PORT), "--spool-port", str(SPOOL_PORT),
             "--admin-port", str(ADMIN_PORT), "--spool-ttl-hours", "2",
             "--heartbeat", "2000", "--dead-timeout", "8000"],
            stdout=self.log, stderr=subprocess.STDOUT)
        deadline = time.time() + 20
        while time.time() < deadline:
            try:
                conn = http.client.HTTPConnection("127.0.0.1", SPOOL_PORT, timeout=1)
                conn.request("GET", "/healthz")
                if conn.getresponse().status == 200:
                    conn.close()
                    return
            except OSError:
                time.sleep(0.2)
        raise RuntimeError("云端未在 20s 内就绪，日志：%s" % log_path)

    def stop(self):
        if self.proc:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.log.close()

    def cleanup(self):
        shutil.rmtree(self.dir, ignore_errors=True)


def http_json(method, path, body=None, sn=None, token=None, port=SPOOL_PORT, extra_headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
    headers = {}
    raw = b""
    if body is not None:
        raw = json.dumps(body, separators=(",", ":")).encode()
        headers["Content-Type"] = "application/json"
    if sn and token:
        ts = str(int(time.time() * 1000))
        signed = path.split("?")[0]
        mac = hmac.new(token.encode(),
                       ("fsrest1:%s:%s:%s:%s" % (sn, method, signed, ts)).encode(),
                       hashlib.sha256).hexdigest()
        headers["Authorization"] = "FSSN sn=%s, ts=%s, mac=%s" % (sn, ts, mac)
    if extra_headers:
        headers.update(extra_headers)
    conn.request(method, path, body=raw, headers=headers)
    response = conn.getresponse()
    data = response.read()
    conn.close()
    try:
        payload = json.loads(data.decode()) if data else {}
    except ValueError:
        payload = {}
    return response.status, payload, data


def http_raw(method, path, body, sn, token, crc="", port=SPOOL_PORT):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
    ts = str(int(time.time() * 1000))
    signed = path.split("?")[0]
    mac = hmac.new(token.encode(), ("fsrest1:%s:%s:%s:%s" % (sn, method, signed, ts)).encode(),
                   hashlib.sha256).hexdigest()
    headers = {"Authorization": "FSSN sn=%s, ts=%s, mac=%s" % (sn, ts, mac),
               "Content-Type": "application/octet-stream"}
    conn.request(method, path, body=body, headers=headers)
    response = conn.getresponse()
    data = response.read()
    conn.close()
    return response.status, data


def test_tunnel(cloud):
    print("[1] 隧道鉴权与在线中转")
    bad = NodeStub(SN_A, "fst_wrong_token")
    bad.send({"t": "hello", "sn": SN_A, "name": "bad", "ver": "fsrelay/1"})
    challenge, _ = bad.wait_for("auth")
    bad.send({"t": "auth", "mac": "00" * 32, "ts": challenge["ts"]})
    error, _ = bad.wait_for("error")
    check("错误 mac 被拒绝", error.get("code") == "unauthorized", str(error))
    bad.close()

    node_a = NodeStub(SN_A, cloud.tokens[SN_A])
    ready_a = node_a.handshake()
    check("A 上线拿到 ready", ready_a.get("epoch", 0) > 0 and ready_a.get("sid"))
    check("ready 携带通道上限", "maxChannels" in ready_a.get("limits", {}))
    check("ready 携带暂存开关", ready_a.get("spool", {}).get("enabled") is True)

    node_b = NodeStub(SN_B, cloud.tokens[SN_B])
    node_b.handshake()
    presence_b = None
    deadline = time.time() + 10
    while time.time() < deadline:
        header, _ = node_a.recv(deadline - time.time())
        if header.get("t") == "presence" and header.get("sn") == SN_B:
            presence_b = header
            break
        node_a.pending.append((header, _))
    check("A 收到 B 上线广播",
          presence_b is not None and presence_b.get("online") is True, str(presence_b))

    # A → B 建立通道
    node_a.send({"t": "open", "cid": 1, "peer": SN_B, "op": "push", "path": "demo/a.bin"})
    open_b, _ = node_b.wait_for("open")
    check("B 收到 open 且发起方为 A", open_b.get("peer") == SN_A and open_b.get("op") == "push")
    b_cid = open_b["cid"]
    node_b.send({"t": "open_ok", "cid": b_cid, "peer": SN_A, "epoch": ready_a["epoch"]})
    open_ok_a, _ = node_a.wait_for("open_ok", cid=1)
    check("A 收到 open_ok", open_ok_a.get("peer") == SN_B)

    # A → B 数据
    payload = os.urandom(256 * 1024)
    node_a.send({"t": "data", "cid": 1, "len": len(payload), "crc": crc_hex(payload)}, payload)
    data_b, body_b = node_b.wait_for("data", cid=b_cid)
    check("B 收到数据且 CID 被云端改写", body_b == payload and data_b["len"] == len(payload))

    # B → A 反向数据
    back = os.urandom(64 * 1024)
    node_b.send({"t": "data", "cid": b_cid, "len": len(back), "crc": crc_hex(back)}, back)
    data_a, body_a = node_a.wait_for("data", cid=1)
    check("A 收到反向数据", body_a == back)

    # 并发 4 通道
    payloads = {}
    for index in range(2, 6):
        node_a.send({"t": "open", "cid": index, "peer": SN_B, "op": "pull",
                     "path": "demo/%d.bin" % index})
        opened, _ = node_b.wait_for("open")
        node_b.send({"t": "open_ok", "cid": opened["cid"], "peer": SN_A,
                     "epoch": ready_a["epoch"]})
        node_a.wait_for("open_ok", cid=index)
        blob = os.urandom(128 * 1024)
        payloads[opened["cid"]] = blob
        node_a.send({"t": "data", "cid": index, "len": len(blob), "crc": crc_hex(blob)}, blob)
    all_ok = True
    for b_channel, blob in payloads.items():
        header, body = node_b.wait_for("data", cid=b_channel)
        all_ok = all_ok and body == blob
    check("4 个并发通道数据互不串扰", all_ok)

    # 关闭通道
    node_a.send({"t": "close", "cid": 1, "half": "both", "reason": "done"})
    close_b, _ = node_b.wait_for("close", cid=b_cid)
    check("B 收到 close", close_b.get("t") == "close")

    # 目标离线
    node_a.send({"t": "open", "cid": 99, "peer": SN_C, "op": "push", "path": "x"})
    offline, _ = node_a.wait_for("open_err", cid=99)
    check("目标离线返回 target_offline", offline.get("code") == "target_offline", str(offline))

    # epoch 抢占
    node_a2 = NodeStub(SN_A, cloud.tokens[SN_A])
    ready2 = node_a2.handshake()
    check("同 SN 重连 epoch 递增", ready2["epoch"] > ready_a["epoch"],
          "%s vs %s" % (ready2["epoch"], ready_a["epoch"]))
    superseded, _ = node_a.wait_for("error")
    check("旧连接收到 superseded", superseded.get("code") == "superseded", str(superseded))
    node_a.close()
    node_a2.wait_for("presence", timeout=10)
    node_b.close()
    return node_a2


def test_spool(cloud):
    print("[2] 离线暂存（推送 / 位图续传 / 下载）")
    node_a = NodeStub(SN_A, cloud.tokens[SN_A])
    node_a.handshake()

    total = 9 * 1024 * 1024 + 12345
    blob = os.urandom(total)
    digest = hashlib.sha256(blob).hexdigest()
    block_size = 4 * 1024 * 1024

    status, reply, _ = http_json("POST", "/v1/spool/uploads",
                                 {"target": SN_B, "path": "demo/big.bin", "size": total,
                                  "sha256": digest, "blockSize": block_size},
                                 SN_A, cloud.tokens[SN_A])
    check("申请上传成功", status == 200 and reply.get("objectId"), str(reply))
    object_id = reply.get("objectId", "")
    check("返回位图长度正确", len(reply.get("blocks", "")) == 3, str(reply.get("blocks")))

    # 只上传第 0、2 块，模拟中断
    for block in (0, 2):
        offset = block * block_size
        chunk = blob[offset:offset + block_size]
        path = "/v1/spool/uploads/%s?block=%d&offset=%d&crc32=%s" % (
            object_id, block, offset, crc_hex(chunk))
        status, body = http_raw("PATCH", path, chunk, SN_A, cloud.tokens[SN_A])
        check("上传第 %d 块" % block, status == 200, body[:200])

    status, reply, _ = http_json("POST", "/v1/spool/uploads",
                                 {"target": SN_B, "path": "demo/big.bin", "size": total,
                                  "sha256": digest, "blockSize": block_size},
                                 SN_A, cloud.tokens[SN_A])
    check("重复申请命中续传", reply.get("resumable") is True and reply.get("objectId") == object_id,
          str(reply))
    check("续传保留原块位图", reply.get("blocks") == "101", str(reply.get("blocks")))

    status, reply, _ = http_json("POST", "/v1/spool/uploads/%s/commit" % object_id, None,
                                 SN_A, cloud.tokens[SN_A])
    check("缺块时 commit 失败", status == 400, str(reply))

    chunk = blob[block_size:2 * block_size]
    path = "/v1/spool/uploads/%s?block=1&offset=%d&crc32=%s" % (
        object_id, block_size, crc_hex(chunk))
    status, body = http_raw("PATCH", path, chunk, SN_A, cloud.tokens[SN_A])
    check("补传第 1 块", status == 200, body[:200])

    status, reply, _ = http_json("POST", "/v1/spool/uploads/%s/commit" % object_id, None,
                                 SN_A, cloud.tokens[SN_A])
    check("commit 成功", status == 200 and reply.get("committed") is True, str(reply))

    # 目标节点上线后能看到待收对象
    node_b = NodeStub(SN_B, cloud.tokens[SN_B])
    ready_b = node_b.handshake()
    objects = ready_b.get("spool", {}).get("objects", [])
    found = [item for item in objects if item.get("objectId") == object_id]
    check("B 上线后 ready 列出待收对象", len(found) == 1, str(objects))

    status, reply, _ = http_json("GET", "/v1/spool/objects", None, SN_B, cloud.tokens[SN_B])
    check("B 能列出自己的待收对象",
          status == 200 and any(item["objectId"] == object_id
                                for item in reply.get("objects", [])), str(reply))

    # 下载并校验
    rebuilt = bytearray()
    for block in range(3):
        path = "/v1/spool/objects/%s?block=%d" % (object_id, block)
        status, data = http_raw("GET", path, b"", SN_B, cloud.tokens[SN_B])
        check("下载第 %d 块" % block, status == 200, str(status))
        rebuilt += data
    check("下载内容 SHA-256 一致", hashlib.sha256(bytes(rebuilt)).hexdigest() == digest)

    status, reply, _ = http_json("GET", "/v1/spool/objects?target=" + SN_A, None,
                                 SN_B, cloud.tokens[SN_B])
    check("越权查询他人暂存被拒", status == 403, str(reply))

    status, reply, _ = http_json("DELETE", "/v1/spool/objects/%s" % object_id, None,
                                 SN_B, cloud.tokens[SN_B])
    check("B 取走后删除对象", status == 200, str(reply))

    status, reply, _ = http_json("GET", "/v1/spool/objects/%s" % object_id, None,
                                 SN_B, cloud.tokens[SN_B])
    check("删除后不可再查", status == 404, str(reply))

    node_a.close()
    node_b.close()


def test_ops(cloud):
    print("[3] 运维接口")
    conn = http.client.HTTPConnection("127.0.0.1", SPOOL_PORT, timeout=5)
    conn.request("GET", "/healthz")
    response = conn.getresponse()
    body = json.loads(response.read().decode())
    check("/healthz 正常", response.status == 200 and body.get("ok") is True, str(body))
    conn.close()

    conn = http.client.HTTPConnection("127.0.0.1", SPOOL_PORT, timeout=5)
    conn.request("GET", "/metrics")
    response = conn.getresponse()
    text = response.read().decode()
    check("/metrics 暴露核心指标",
          "fsrelay_sessions_online" in text and "fsrelay_bytes_in_total" in text)
    conn.close()

    conn = http.client.HTTPConnection("127.0.0.1", ADMIN_PORT, timeout=5)
    conn.request("GET", "/admin/nodes")
    response = conn.getresponse()
    body = json.loads(response.read().decode())
    conn.close()
    sns = [item.get("sn") for item in body.get("nodes", [])]
    check("管理接口列出已登记节点", SN_A in sns and SN_B in sns, str(sns))

    conn = http.client.HTTPConnection("127.0.0.1", ADMIN_PORT, timeout=5)
    conn.request("GET", "/admin/state")
    response = conn.getresponse()
    state = json.loads(response.read().decode())
    conn.close()
    check("管理接口返回在线状态", "online" in state and "channels" in state, str(state))


def main():
    if not os.path.exists(BIN):
        print("找不到云端可执行文件：%s" % BIN)
        return 2

    cloud = Cloud()
    try:
        for sn in (SN_A, SN_B, SN_C):
            cloud.register(sn)
        cloud.start()
        try:
            test_tunnel(cloud)
            test_spool(cloud)
            test_ops(cloud)
        finally:
            cloud.stop()
            log_path = os.path.join(cloud.dir, "cloud.log")
            if FAIL > 0 and os.path.exists(log_path):
                print("\n---- 云端日志尾部 ----")
                with open(log_path, "r", encoding="utf-8", errors="replace") as handle:
                    print("".join(handle.readlines()[-40:]))
    finally:
        cloud.cleanup()

    print("\n结果：%d 通过，%d 失败" % (PASS, FAIL))
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
