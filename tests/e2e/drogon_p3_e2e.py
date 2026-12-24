#!/usr/bin/env python3
"""P3 Drogon 升级 Web 端到端测试（接入服务器鉴权/会话/进程控制 + 音视频帧流/电视墙）。

覆盖：
  DP-13 接入服务器免登录首页与受保护接口契约逐路径一致
  DP-14 超级管理员登录、会话 Cookie、登出生命周期双栈一致
  DP-15 经 Drogon 执行受保护进程控制接口（不触发真实进程动作）
  DP-16 音视频管理服务器电视墙与 JPEG 帧流接口双栈逐字节一致 + 100 并发
  DP-17 六台 Drogon 并行实例同时在线且无 /tmp/drogon.lock 阻塞

用法：python3 tests/e2e/drogon_p3_e2e.py [--host 127.0.0.1]
"""
import argparse
import concurrent.futures
import http.client
import json
import sys
import time


def fetch(port, method, path, body=None, cookie=None, timeout=6):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    headers = {}
    if body is not None:
        headers["Content-Type"] = "application/json"
    if cookie:
        headers["Cookie"] = cookie
    conn.request(method, path, json.dumps(body) if body is not None else None, headers)
    resp = conn.getresponse()
    data = resp.read()
    hdrs = {k.lower(): v for k, v in resp.getheaders()}
    status = resp.status
    conn.close()
    return status, data, hdrs


def cookie_pair(hdrs):
    raw = hdrs.get("set-cookie", "")
    return raw.split(";")[0] if raw else ""


def normalize_volatile(raw):
    """Mask live counters/timestamps that can change between two requests."""
    try:
        obj = json.loads(raw.decode("utf-8"))
    except (ValueError, UnicodeDecodeError):
        return raw

    def strip(value):
        if isinstance(value, dict):
            return {k: ("<VOLATILE>" if k in (
                "lastProbeMs", "onlineSeconds", "onlineClients",
                "lastSeenUs", "connectedAtUs") else strip(v))
                for k, v in value.items()}
        if isinstance(value, list):
            return [strip(x) for x in value]
        return value

    return json.dumps(strip(obj), sort_keys=True, ensure_ascii=False).encode("utf-8")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    args = ap.parse_args()
    results = []

    def check(case, ok, detail=""):
        results.append((case, bool(ok), detail))
        print("%s %-6s %s" % ("PASS" if ok else "FAIL", case, detail))

    access_legacy, access_drogon = 18080, 19636
    av_legacy, av_drogon = 19610, 19635

    # DP-13: public pages & unauthenticated protected APIs
    public_paths = ["/", "/api/clients", "/api/session", "/super/",
                    "/api/state", "/api/groups", "/api/events", "/api/logs"]
    mismatches = []
    for path in public_paths:
        s1, b1, _ = fetch(access_legacy, "GET", path)
        s2, b2, _ = fetch(access_drogon, "GET", path)
        if s1 != s2 or normalize_volatile(b1) != normalize_volatile(b2):
            mismatches.append("%s (%s/%s vs %s/%s)" % (path, s1, len(b1), s2, len(b2)))
    check("DP-13", not mismatches,
          "%d paths identical; mismatches=%s" % (len(public_paths), mismatches))

    # DP-14: wrong password, login, session, logout
    s1, b1, _ = fetch(access_legacy, "POST", "/api/login",
                      {"account": "admin", "password": "wrong"})
    s2, b2, _ = fetch(access_drogon, "POST", "/api/login",
                      {"account": "admin", "password": "wrong"})
    wrong_ok = s1 == s2 == 401 and b1 == b2

    s1, b1, h1 = fetch(access_legacy, "POST", "/api/login",
                       {"account": "admin", "password": "admin"})
    s2, b2, h2 = fetch(access_drogon, "POST", "/api/login",
                       {"account": "admin", "password": "admin"})
    c1, c2 = cookie_pair(h1), cookie_pair(h2)
    login_ok = s1 == s2 == 200 and b1 == b2 and \
               c1.startswith("sp_admin_session=") and c2.startswith("sp_admin_session=")

    auth_parity = True
    auth_detail = []
    for path in ["/super/", "/api/state", "/api/groups", "/api/program-types", "/api/session"]:
        r1 = fetch(access_legacy, "GET", path, cookie=c1)
        r2 = fetch(access_drogon, "GET", path, cookie=c2)
        same = r1[0] == r2[0] == 200 and \
               normalize_volatile(r1[1]) == normalize_volatile(r2[1])
        auth_parity = auth_parity and same
        auth_detail.append("%s:%s" % (path, "ok" if same else "diff"))
    console_ok = b"<title>SharePanel" in fetch(access_legacy, "GET", "/super/", cookie=c1)[1] or \
                 b"groupFilter" in fetch(access_drogon, "GET", "/super/", cookie=c2)[1]

    o1 = fetch(access_legacy, "POST", "/api/logout", {}, cookie=c1)
    o2 = fetch(access_drogon, "POST", "/api/logout", {}, cookie=c2)
    post_logout = fetch(access_legacy, "GET", "/api/state", cookie=c1)[0] == 401 and \
                  fetch(access_drogon, "GET", "/api/state", cookie=c2)[0] == 401
    logout_ok = o1[0] == o2[0] == 200 and o1[1] == o2[1] and \
                "Max-Age=0" in o1[2].get("set-cookie", "") and \
                "Max-Age=0" in o2[2].get("set-cookie", "") and post_logout
    check("DP-14", wrong_ok and login_ok and auth_parity and console_ok and logout_ok,
          "wrong=%s login=%s console=%s auth=%s logout=%s [%s]" %
          (wrong_ok, login_ok, console_ok, logout_ok, auth_parity, ",".join(auth_detail)))

    # DP-15: authenticated process action path on Drogon (invalid action, no side effects)
    _, _, hl = fetch(access_legacy, "POST", "/api/login",
                     {"account": "admin", "password": "admin"})
    _, _, hd = fetch(access_drogon, "POST", "/api/login",
                     {"account": "admin", "password": "admin"})
    cl, cd = cookie_pair(hl), cookie_pair(hd)
    payload = {"action": "p3-probe", "name": "access-server"}
    p1 = fetch(access_legacy, "POST", "/api/process/action", payload, cookie=cl)
    p2 = fetch(access_drogon, "POST", "/api/process/action", payload, cookie=cd)
    unauth = fetch(access_drogon, "POST", "/api/process/action", payload)
    check("DP-15", p1[0] == p2[0] == 400 and p1[1] == p2[1] and unauth[0] == 401,
          "legacy=%s drogon=%s unauth=%d" % (p1[1].decode(), p2[1].decode(), unauth[0]))
    fetch(access_legacy, "POST", "/api/logout", {}, cookie=cl)
    fetch(access_drogon, "POST", "/api/logout", {}, cookie=cd)

    # DP-16: AV management TV wall & JPEG frame stream parity + 100 concurrent
    frame_paths = ["/", "/api/state", "/api/rooms", "/api/players",
                   "/api/frames", "/api/frame?groupId=1002&guid=p3-probe",
                   "/api/logs", "/api/files"]
    f_mismatches = []
    for path in frame_paths:
        s1, b1, h1 = fetch(av_legacy, "GET", path)
        s2, b2, h2 = fetch(av_drogon, "GET", path)
        ct1 = h1.get("content-type", "")
        ct2 = h2.get("content-type", "")
        if s1 != s2 or b1 != b2 or ct1 != ct2:
            f_mismatches.append("%s (%s/%s/%s vs %s/%s/%s)" %
                                (path, s1, ct1, len(b1), s2, ct2, len(b2)))

    def hit(i):
        path = "/api/frame?groupId=1002&guid=p3-probe" if i % 2 else "/api/frames"
        return fetch(av_drogon, "GET", path)[0]

    with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
        codes = list(pool.map(hit, range(100)))
    frame_ok = not f_mismatches and all(c in (200, 404) for c in codes)
    check("DP-16", frame_ok,
          "%d paths identical; 100 concurrent ok=%d/100; mismatches=%s" %
          (len(frame_paths), sum(1 for c in codes if c in (200, 404)), f_mismatches))

    # DP-17: all six Drogon instances online concurrently
    drogon_ports = [19631, 19632, 19633, 19634, 19635, 19636]
    alive = [p for p in drogon_ports
             if fetch(p, "GET", "/", timeout=3)[0] == 200]
    lock_held = False
    try:
        with open("/tmp/drogon.lock", "a+") as fp:
            import fcntl
            try:
                fcntl.flock(fp, fcntl.LOCK_EX | fcntl.LOCK_NB)
                fcntl.flock(fp, fcntl.LOCK_UN)
            except BlockingIOError:
                lock_held = True
    except OSError:
        pass
    check("DP-17", len(alive) == len(drogon_ports) and not lock_held,
          "drogon instances=%d/6 lockHeld=%s" % (len(alive), lock_held))

    passed = sum(1 for _, ok, _ in results if ok)
    print("TOTAL %d/%d PASS" % (passed, len(results)))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
