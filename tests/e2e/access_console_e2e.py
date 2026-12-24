#!/usr/bin/env python3
"""End-to-end verification of the access-server aggregate Web/UI console.

Covers:
  AC-01 login / unauthorized guard
  AC-02 live connected clients from /api/clients
  AC-03 client + server online/offline events from /api/events
  AC-04 aggregated Web/UI links from /api/links
  AC-05 /api/state includes onlineClients and supervisor processes
  AC-06 /api/process/action rejects unknown process / unsupported action
  AC-07 desktop UI self-test (when --ui-exe is provided)
"""
import argparse
import http.cookiejar
import json
import subprocess
import sys
import urllib.error
import urllib.parse
import urllib.request


class Client:
    def __init__(self, base):
        self.base = base.rstrip("/")
        self.jar = http.cookiejar.CookieJar()
        self.opener = urllib.request.build_opener(
            urllib.request.HTTPCookieProcessor(self.jar))

    def request(self, method, path, body=None):
        data = None
        headers = {"Accept": "application/json"}
        if body is not None:
            data = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"
        req = urllib.request.Request(self.base + path, data=data,
                                     headers=headers, method=method)
        try:
            with self.opener.open(req, timeout=10) as resp:
                raw = resp.read()
                return resp.status, json.loads(raw.decode("utf-8")) if raw else {}
        except urllib.error.HTTPError as exc:
            raw = exc.read()
            try:
                payload = json.loads(raw.decode("utf-8"))
            except Exception:
                payload = {"raw": raw.decode("utf-8", errors="replace")}
            return exc.code, payload


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="192.168.1.13")
    parser.add_argument("--port", type=int, default=18080)
    parser.add_argument("--account", default="admin")
    parser.add_argument("--password", default="admin")
    parser.add_argument("--ui-exe", default="")
    parser.add_argument("--console-url", default="")
    args = parser.parse_args()

    base = "http://%s:%d" % (args.host, args.port)
    c = Client(base)
    results = []

    def check(case, cond, detail):
        results.append((case, bool(cond), detail))
        print("%s %-6s %s" % ("PASS" if cond else "FAIL", case, detail))

    code, session = c.request("GET", "/api/session")
    check("AC-01", code == 200 and session.get("authenticated") is False,
          "unauthenticated /api/session -> HTTP %s" % code)
    code, _ = c.request("GET", "/api/clients")
    check("AC-01", code == 401, "/api/clients without login -> HTTP %s" % code)
    code, login = c.request("POST", "/api/login",
                            {"account": args.account, "password": args.password})
    check("AC-01", code == 200 and login.get("authenticated") is True,
          "login account=%s -> HTTP %s" % (args.account, code))

    code, clients = c.request("GET", "/api/clients")
    items = clients.get("clients", [])
    check("AC-02", code == 200 and clients.get("ok") and isinstance(items, list)
          and clients.get("onlineCount") == len(items),
          "onlineCount=%s clients=%d" % (clients.get("onlineCount"), len(items)))
    if items:
        keys = {"guid", "name", "groupId", "roleName", "transport", "transportAddress"}
        check("AC-02", all(keys.issubset(set(item.keys())) for item in items),
              "client fields: %s" % ", ".join(sorted(items[0].keys())))
    else:
        check("AC-02", True, "no online clients in this environment")

    code, events = c.request("GET", "/api/events?limit=200")
    evs = events.get("events", [])
    kinds = {e.get("kind") for e in evs}
    check("AC-03", code == 200 and events.get("ok") and isinstance(evs, list)
          and ("client.online" in kinds or "server.online" in kinds),
          "events=%d kinds=%s" % (len(evs), ",".join(sorted(kinds)) or "none"))
    code, filtered = c.request("GET", "/api/events?kind=server&limit=50")
    check("AC-03", code == 200 and all(
        str(e.get("kind", "")).startswith("server") for e in filtered.get("events", [])),
        "server-only filter -> %d events" % len(filtered.get("events", [])))

    code, links = c.request("GET", "/api/links")
    servers = links.get("servers", [])
    names = {s.get("identity") for s in servers}
    expected = {"access-server", "gateway-management", "av-management",
                "show-server", "group-relay", "file-server", "supervisor"}
    check("AC-04", code == 200 and expected.issubset(names),
          "servers=%d identities=%s" % (len(servers), ",".join(sorted(names))))
    urls_ok = all(s.get("webUrl", "").startswith("http://") and
                  str(s.get("webPort")) in s.get("webUrl", "") for s in servers
                  if s.get("webPort"))
    check("AC-04", urls_ok, "all configured webUrl include port")
    ui_entries = [s for s in servers if s.get("uiUrl") or s.get("uiCommand")]
    check("AC-04", len(ui_entries) >= 3, "UI entries=%d" % len(ui_entries))

    code, state = c.request("GET", "/api/state")
    procs = state.get("supervisor", {}).get("processes", [])
    check("AC-05", code == 200 and "onlineClients" in state
          and state.get("supervisor", {}).get("available") is True
          and len(procs) >= 8,
          "onlineClients=%s supervisorProcesses=%d" % (state.get("onlineClients"), len(procs)))

    code, bad = c.request("POST", "/api/process/action",
                          {"action": "shutdown", "name": "nonexistent;rm -rf /"})
    check("AC-06", code == 400 and bad.get("ok") is False,
          "invalid process rejected -> HTTP %s" % code)
    code, bad = c.request("POST", "/api/process/action",
                          {"action": "explode", "name": "access-server"})
    check("AC-06", code == 400 and bad.get("ok") is False,
          "unsupported action rejected -> HTTP %s" % code)

    if args.ui_exe:
        url = args.console_url or base + "/"
        try:
            proc = subprocess.run(
                [args.ui_exe, "--console-url", url, "--self-test-ms", "1500"],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                timeout=20, text=True, errors="replace")
            out = proc.stdout
            check("AC-07", proc.returncode == 0 and "UI_READY" in out,
                  "ui exit=%s %s" % (proc.returncode,
                                     out.strip().splitlines()[-1] if out.strip() else "no output"))
        except Exception as exc:
            check("AC-07", False, "ui self-test error: %s" % exc)

    failed = [r for r in results if not r[1]]
    print("\nTOTAL %d/%d PASS" % (len(results) - len(failed), len(results)))
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
