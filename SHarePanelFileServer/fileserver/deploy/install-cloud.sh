#!/usr/bin/env bash
# FileServer 云端中转服务 —— Linux 部署脚本（systemd，含自签证书生成）
#
# 用法：
#   sudo ./install-cloud.sh --bin /opt/fileserver-cloud/FileServerCloud \
#        --cert /etc/fileserver-cloud/server.crt --key /etc/fileserver-cloud/server.key
#
#   # 没有证书时先自签（域名/IP 用 --host 指定；生产请换正式证书）：
#   sudo ./install-cloud.sh --gen-cert --host relay.example.com
#
#   # WSL2 / 无 root 场景用用户级 systemd：
#   ./install-cloud.sh --user-mode --bin ~/fsbuild/bin/FileServerCloud --gen-cert --host 127.0.0.1
#
# 参数：
#   --bin PATH         FileServerCloud 可执行文件（默认 /opt/fileserver-cloud/FileServerCloud）
#   --data-dir PATH    数据目录（默认 /var/lib/fileserver-cloud；用户级默认 ~/fscloud/data）
#   --cert/--key PATH  TLS 证书与私钥（默认 <data-dir 同级>/server.crt|server.key）
#   --host NAME        生成自签证书时的 CN/SAN（可多次指定，默认 localhost + 127.0.0.1）
#   --gen-cert         生成自签 CA 与服务器证书（CA 会打印给节点做 --cloud-ca）
#   --user-mode        安装到 ~/.config/systemd/user（无需 root）
#   --tunnel-port/--spool-port/--admin-port   端口（默认 9700/9701/0；管理端口默认不监听）
#   --spool-ttl-hours / --max-spool-bytes     暂存策略（默认 168 小时 / 100 GiB）
#   --uninstall        停止并删除服务单元（保留数据）
set -euo pipefail

BIN_PATH="/opt/fileserver-cloud/FileServerCloud"
DATA_DIR=""
CERT=""
KEY=""
HOSTS=()
GEN_CERT=0
USER_MODE=0
TUNNEL_PORT=9700
SPOOL_PORT=9701
ADMIN_PORT=0
SPOOL_TTL=168
MAX_SPOOL=107374182400
UNINSTALL=0
SERVICE_NAME="fileserver-cloud"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --bin) BIN_PATH="$2"; shift 2;;
    --data-dir) DATA_DIR="$2"; shift 2;;
    --cert) CERT="$2"; shift 2;;
    --key) KEY="$2"; shift 2;;
    --host) HOSTS+=("$2"); shift 2;;
    --gen-cert) GEN_CERT=1; shift;;
    --user-mode) USER_MODE=1; shift;;
    --tunnel-port) TUNNEL_PORT="$2"; shift 2;;
    --spool-port) SPOOL_PORT="$2"; shift 2;;
    --admin-port) ADMIN_PORT="$2"; shift 2;;
    --spool-ttl-hours) SPOOL_TTL="$2"; shift 2;;
    --max-spool-bytes) MAX_SPOOL="$2"; shift 2;;
    --uninstall) UNINSTALL=1; shift;;
    -h|--help) sed -n '1,30p' "$0"; exit 0;;
    *) echo "未知参数：$1" >&2; exit 2;;
  esac
done

if [[ $EUID -eq 0 || $USER_MODE -eq 1 ]]; then SUDO=""; else SUDO="sudo"; fi
if [[ -z "$SUDO" ]]; then :; elif ! sudo -n true 2>/dev/null; then
  echo "需要 root 权限：请用 sudo 运行，或改用 --user-mode" >&2
  exit 1
fi
if [[ $USER_MODE -eq 1 ]]; then
  UNIT_DIR="$HOME/.config/systemd/user"
  SYSTEMCTL="systemctl --user"
  if [[ -z "$DATA_DIR" ]]; then DATA_DIR="$HOME/fscloud/data"; fi
  WANTED_BY="default.target"
  EXTRA_SERVICE=$'# 用户级实例需要 linger 才能在未登录时自启：loginctl enable-linger'
else
  UNIT_DIR="/etc/systemd/system"
  SYSTEMCTL="systemctl"
  if [[ -z "$DATA_DIR" ]]; then DATA_DIR="/var/lib/fileserver-cloud"; fi
  WANTED_BY="multi-user.target"
  EXTRA_SERVICE=""
fi
CONF_DIR="$(dirname "$DATA_DIR")"
if [[ -z "$CERT" ]]; then CERT="$CONF_DIR/server.crt"; fi
if [[ -z "$KEY" ]]; then KEY="$CONF_DIR/server.key"; fi

if [[ $UNINSTALL -eq 1 ]]; then
  $SYSTEMCTL stop "$SERVICE_NAME" 2>/dev/null || true
  $SYSTEMCTL disable "$SERVICE_NAME" 2>/dev/null || true
  $SUDO rm -f "$UNIT_DIR/$SERVICE_NAME.service"
  $SYSTEMCTL daemon-reload || true
  echo "已卸载 $SERVICE_NAME（数据目录 $DATA_DIR 保留）"
  exit 0
fi

if [[ ! -x "$BIN_PATH" ]]; then
  echo "可执行文件不存在或不可执行：$BIN_PATH" >&2
  exit 1
fi

$SUDO mkdir -p "$DATA_DIR" "$(dirname "$CERT")"
if [[ ${#HOSTS[@]} -eq 0 ]]; then HOSTS=(localhost 127.0.0.1); fi

if [[ $GEN_CERT -eq 1 ]]; then
  CA_KEY="$(dirname "$CERT")/ca.key"
  CA_CRT="$(dirname "$CERT")/ca.crt"
  SAN="$(dirname "$CERT")/san.ext"
  SUBJ_ALT=""
  for host in "${HOSTS[@]}"; do
    if [[ "$host" =~ ^[0-9.]+$ ]]; then
      SUBJ_ALT+="IP:$host,"
    else
      SUBJ_ALT+="DNS:$host,"
    fi
  done
  SUBJ_ALT="${SUBJ_ALT%,}"
  cat > "$SAN" <<EOF
basicConstraints=critical,CA:FALSE
keyUsage=critical,digitalSignature,keyEncipherment
extendedKeyUsage=serverAuth
subjectAltName=$SUBJ_ALT
EOF
  if [[ ! -f "$CA_CRT" ]]; then
    openssl req -x509 -newkey rsa:3072 -nodes -days 3650 -keyout "$CA_KEY" -out "$CA_CRT" \
      -subj "/CN=FileServer-Cloud-CA" \
      -addext "basicConstraints=critical,CA:TRUE" \
      -addext "keyUsage=critical,keyCertSign,cRLSign" >/dev/null 2>&1
    echo "已生成自签 CA：$CA_CRT（节点侧 --cloud-ca 用它）"
  fi
  openssl req -newkey rsa:2048 -nodes -keyout "$KEY" -out "$(dirname "$CERT")/server.csr" \
    -subj "/CN=${HOSTS[0]}" >/dev/null 2>&1
  openssl x509 -req -in "$(dirname "$CERT")/server.csr" -CA "$CA_CRT" -CAkey "$CA_KEY" \
    -CAcreateserial -days 825 -extfile "$SAN" -out "$CERT" >/dev/null 2>&1
  rm -f "$(dirname "$CERT")/server.csr"
  chmod 600 "$KEY"
  echo "已生成服务器证书：$CERT（SAN=$SUBJ_ALT）"
fi

if [[ ! -f "$CERT" || ! -f "$KEY" ]]; then
  echo "证书缺失：$CERT / $KEY（可用 --gen-cert 生成，或放入正式证书）" >&2
  exit 1
fi

UNIT="[Unit]
Description=FileServer Cloud Relay
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
ExecStart=$BIN_PATH --data-dir $DATA_DIR --cert $CERT --key $KEY \\
  --tunnel-port $TUNNEL_PORT --spool-port $SPOOL_PORT --admin-port $ADMIN_PORT \\
  --spool-ttl-hours $SPOOL_TTL --max-spool-bytes $MAX_SPOOL \\
  --log-file $DATA_DIR/cloud.log --log-max-size 20971520 --log-max-files 7
Restart=always
RestartSec=2
LimitNOFILE=65536
NoNewPrivileges=true
PrivateTmp=true
$EXTRA_SERVICE

[Install]
WantedBy=$WANTED_BY"

$SUDO mkdir -p "$UNIT_DIR"
echo "$UNIT" | $SUDO tee "$UNIT_DIR/$SERVICE_NAME.service" >/dev/null

$SYSTEMCTL daemon-reload
$SYSTEMCTL enable "$SERVICE_NAME"
$SYSTEMCTL restart "$SERVICE_NAME"
sleep 1
$SYSTEMCTL --no-pager status "$SERVICE_NAME" | head -12 || true

cat <<EOF

部署完成：
  程序    $BIN_PATH
  数据    $DATA_DIR
  证书    $CERT
  端口    隧道 $TUNNEL_PORT / 暂存 $SPOOL_PORT / 管理 127.0.0.1:$ADMIN_PORT

后续步骤：
  1. 放行端口：sudo ufw allow $TUNNEL_PORT/tcp && sudo ufw allow $SPOOL_PORT/tcp
  2. 登记节点并取一次性令牌：
     $BIN_PATH --data-dir $DATA_DIR --add-node FS-YYYYMMDD-XXXXXX --name office-pc
  3. 配置访问控制（默认拒绝）：
     $BIN_PATH --data-dir $DATA_DIR --set-acl 'FS-YYYYMMDD-*:*:push,pull'
  4. 节点侧：
     FileServer --cloud-url fstls://<域名>:$TUNNEL_PORT --cloud-ca <ca.crt> \\
                --cloud-token-file <token 文件> --to-sn <目标 SN> --send <本地>=<远端>
EOF
