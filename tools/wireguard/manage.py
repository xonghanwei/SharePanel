#!/usr/bin/env python3
"""Manage a WireGuard hub for remote access to SharePanel Web consoles.

The hub is expected to run on the RK3576 board. Generated private keys and
peer configs are written under build-wireguard/, which is ignored by git.
"""

import argparse
import json
import os
import sys
from pathlib import Path

try:
    import paramiko
except ImportError:
    sys.exit("paramiko is required: pip install paramiko")


OUT_DIR = Path("build-wireguard")
STATE_PATH = OUT_DIR / "peers.json"
SERVER_DIR = "/etc/wireguard"
SERVER_CONF = f"{SERVER_DIR}/wg0.conf"
NETWORK = "10.99.0.0/24"
LISTEN_PORT = 51820


def connect(args):
    client = paramiko.SSHClient()
    client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    client.connect(
        args.host,
        port=args.port,
        username=args.user,
        password=args.password,
        timeout=args.timeout,
    )
    return client


def run(client, command, timeout=180):
    _, stdout, stderr = client.exec_command(command, timeout=timeout)
    out = stdout.read().decode(errors="replace").strip()
    err = stderr.read().decode(errors="replace").strip()
    rc = stdout.channel.recv_exit_status()
    if rc != 0:
        raise RuntimeError(f"remote command failed ({rc}): {command}\n{out}\n{err}")
    return out


def write_remote(client, path, content, mode=0o600):
    sftp = client.open_sftp()
    try:
        with sftp.file(path, "w") as handle:
            handle.write(content)
        sftp.chmod(path, mode)
    finally:
        sftp.close()


def read_remote(client, path):
    sftp = client.open_sftp()
    try:
        with sftp.file(path, "r") as handle:
            return handle.read().decode().strip()
    finally:
        sftp.close()


def load_state():
    if STATE_PATH.exists():
        return json.loads(STATE_PATH.read_text(encoding="utf-8"))
    return {"server": {}, "peers": {}}


def save_state(state):
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    STATE_PATH.write_text(json.dumps(state, indent=2, ensure_ascii=False), encoding="utf-8")
    os.chmod(STATE_PATH, 0o600)


def ensure_tools(client):
    if run(client, "command -v wg || true"):
        return
    raise SystemExit("wireguard-tools is missing on the server; install it with apt install wireguard-tools")


def next_peer_ip(state):
    used = {int(value["ip"]) for value in state["peers"].values()}
    for host in range(2, 254):
        if host not in used:
            return host
    raise SystemExit("no free WireGuard address in 10.99.0.0/24")


def init_server(args, client):
    ensure_tools(client)
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    run(client, f"mkdir -p {SERVER_DIR} && chmod 700 {SERVER_DIR}")
    run(client, "test -s %s/server_private.key || (umask 077; wg genkey > %s/server_private.key; wg pubkey < %s/server_private.key > %s/server_public.key)" %
        (SERVER_DIR, SERVER_DIR, SERVER_DIR, SERVER_DIR))
    private_key = read_remote(client, f"{SERVER_DIR}/server_private.key")
    public_key = read_remote(client, f"{SERVER_DIR}/server_public.key")

    config = f"""[Interface]
Address = 10.99.0.1/24
ListenPort = {LISTEN_PORT}
PrivateKey = {private_key}
SaveConfig = true
PostUp = iptables -A FORWARD -i %i -j ACCEPT; iptables -A FORWARD -o %i -j ACCEPT
PostDown = iptables -D FORWARD -i %i -j ACCEPT; iptables -D FORWARD -o %i -j ACCEPT
"""
    write_remote(client, SERVER_CONF, config)
    run(client, "sysctl -w net.ipv4.ip_forward=1")
    run(client, "grep -q '^net.ipv4.ip_forward=1' /etc/sysctl.conf || echo 'net.ipv4.ip_forward=1' >> /etc/sysctl.conf")
    run(client, "iptables -C FORWARD -i wg0 -j ACCEPT 2>/dev/null || iptables -A FORWARD -i wg0 -j ACCEPT")
    run(client, "iptables -C FORWARD -o wg0 -j ACCEPT 2>/dev/null || iptables -A FORWARD -o wg0 -j ACCEPT")

    has_kernel_module = run(client, "modprobe wireguard 2>/dev/null && echo yes || echo no") == "yes"
    if has_kernel_module:
        if "wg0" not in run(client, "wg show interfaces || true"):
            run(client, "wg-quick up wg0")
        else:
            run(client, "wg-quick down wg0 && wg-quick up wg0")
    else:
        if not run(client, "command -v wireguard || true"):
            raise SystemExit("kernel WireGuard module and wireguard-go are both unavailable")
        run(client, "ip link delete wg0 2>/dev/null || true")
        run(client, "wireguard wg0")
        run(client, f"wg set wg0 private-key {SERVER_DIR}/server_private.key listen-port {LISTEN_PORT}")
        run(client, "ip address add 10.99.0.1/24 dev wg0")
        run(client, "ip link set up dev wg0")

    (OUT_DIR / "server_public.key").write_text(public_key + "\n", encoding="utf-8")
    state = load_state()
    state["server"] = {"host": args.host, "port": LISTEN_PORT, "public_key": public_key}
    save_state(state)
    print(f"WireGuard hub initialized: 10.99.0.1/24 on {args.host}:{LISTEN_PORT}")
    print(f"Server public key saved to {OUT_DIR / 'server_public.key'}")


def add_peer(args, client):
    ensure_tools(client)
    state = load_state()
    if not state["server"]:
        raise SystemExit("run init-server first")
    name = args.name.strip()
    if not name:
        raise SystemExit("peer name is required")
    if name in state["peers"]:
        print(f"peer {name} already exists: {OUT_DIR / (name + '.conf')}")
        return

    host = next_peer_ip(state)
    private_key = run(client, "wg genkey")
    public_key = run(client, f"printf '%s' '{private_key}' | wg pubkey")
    run(client, f"wg set wg0 peer {public_key} allowed-ips 10.99.0.{host}/32")
    run(client,
        f"grep -q '{public_key}' {SERVER_CONF} || "
        f"printf '\\n[Peer]\\nPublicKey = {public_key}\\nAllowedIPs = 10.99.0.{host}/32\\n' >> {SERVER_CONF}")

    endpoint = args.endpoint or f"{args.host}:{LISTEN_PORT}"
    client_conf = f"""[Interface]
PrivateKey = {private_key}
Address = 10.99.0.{host}/32
DNS = 1.1.1.1

[Peer]
PublicKey = {state['server']['public_key']}
AllowedIPs = {NETWORK}
Endpoint = {endpoint}
PersistentKeepalive = 25
"""
    config_path = OUT_DIR / f"{name}.conf"
    config_path.write_text(client_conf, encoding="utf-8")
    os.chmod(config_path, 0o600)
    state["peers"][name] = {
        "ip": host,
        "public_key": public_key,
        "config": str(config_path),
    }
    save_state(state)
    print(f"added peer {name}: 10.99.0.{host}")
    print(f"client config: {config_path}")


def show_status(args, client):
    ensure_tools(client)
    print(run(client, "wg show wg0"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default=os.environ.get("WG_HOST", "192.168.1.29"))
    parser.add_argument("--port", type=int, default=22)
    parser.add_argument("--user", default=os.environ.get("WG_USER", "root"))
    parser.add_argument("--password", default=os.environ.get("WG_PASSWORD", "123456"))
    parser.add_argument("--timeout", type=int, default=15)
    sub = parser.add_subparsers(dest="command", required=True)

    init = sub.add_parser("init-server", help="initialize wg0 on the hub")
    init.set_defaults(func=init_server)

    peer = sub.add_parser("add-peer", help="generate and register a peer config")
    peer.add_argument("name")
    peer.add_argument("--endpoint", help="public endpoint, e.g. 1.2.3.4:51820")
    peer.set_defaults(func=add_peer)

    show = sub.add_parser("show", help="show wg0 status")
    show.set_defaults(func=show_status)

    args = parser.parse_args()
    client = connect(args)
    try:
        args.func(args, client)
    finally:
        client.close()


if __name__ == "__main__":
    main()
