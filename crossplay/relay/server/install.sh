#!/bin/sh
# VegasLink relay - install (or update) it on a Linux cloud server as a service.
#
#   sudo sh install.sh
#
# Runs the relay on UDP 31000 (PORT=... to change) under systemd, so it starts with the
# server and restarts if it stops. A key and a host secret are made up the first time and
# kept in /etc/vegaslink-relay.conf; running this again (to update) keeps them.
# At the end it prints what goes on the console and the PCs.
set -e

if [ "$(id -u)" != 0 ]; then
    echo "Run it as root:  sudo sh install.sh"
    exit 1
fi
HERE=$(cd "$(dirname "$0")" && pwd)
CONF=/etc/vegaslink-relay.conf
BIN=/opt/vegaslink/vegaslink_relay
mkdir -p /opt/vegaslink /var/lib/vegaslink

# --- the program: the ready-made one on x86-64 servers, built from source on others (ARM)
systemctl stop vegaslink-relay 2>/dev/null || true
if [ "$(uname -m)" = x86_64 ]; then
    install -m 755 "$HERE/vegaslink_relay" "$BIN"
else
    echo "This server is $(uname -m): building the relay from source..."
    if ! command -v cc >/dev/null 2>&1; then
        if command -v apt-get >/dev/null 2>&1; then
            apt-get update -q && apt-get install -y -q gcc libc6-dev
        elif command -v dnf >/dev/null 2>&1; then
            dnf install -y gcc glibc-devel
        else
            echo "No C compiler and no apt/dnf to install one - install gcc and run this again."
            exit 1
        fi
    fi
    (cd "$HERE/src" && cc -std=c99 -D_DEFAULT_SOURCE -D_GNU_SOURCE -O2 -pthread -o "$BIN" \
        relay/vlrelay_main.c relay/xbr_core.c relay/bdisc.c common/vlcrypto.c xbox/core/xbx_host.c)
fi

# --- settings: made up once, kept after
random() { tr -dc 'A-Za-z0-9' </dev/urandom | head -c "$1"; }
if [ ! -f "$CONF" ]; then
    {
        echo "PORT=${PORT:-31000}"
        echo "KEY=${KEY:-$(random 16)}"
        echo "SECRET=${SECRET:-$(random 24)}"
        echo "MAX=${MAX:-16}"
    } >"$CONF"
    chmod 600 "$CONF"
fi
. "$CONF"

# --- the service (runs as its own user, can only write its log folder)
id vegaslink >/dev/null 2>&1 ||
    useradd --system --home-dir /var/lib/vegaslink --shell /usr/sbin/nologin vegaslink
chown vegaslink /var/lib/vegaslink
cat >/etc/systemd/system/vegaslink-relay.service <<EOF
[Unit]
Description=VegasLink crossplay relay
After=network-online.target
Wants=network-online.target

[Service]
User=vegaslink
WorkingDirectory=/var/lib/vegaslink
EnvironmentFile=$CONF
ExecStart=$BIN relay --port \${PORT} --key \${KEY} --host-secret \${SECRET} --max \${MAX} --capture off
Restart=always
RestartSec=2
NoNewPrivileges=true
ProtectSystem=strict
ProtectHome=true
ReadWritePaths=/var/lib/vegaslink

[Install]
WantedBy=multi-user.target
EOF
cat >/etc/logrotate.d/vegaslink-relay <<EOF
/var/lib/vegaslink/vegaslink_relay.log {
    weekly
    rotate 4
    compress
    missingok
    copytruncate
}
EOF

# --- the server's own firewall (the provider's, if it has one, is up to you - see README)
if command -v ufw >/dev/null 2>&1 && ufw status 2>/dev/null | grep -q "Status: active"; then
    ufw allow "$PORT/udp" >/dev/null
fi
if command -v firewall-cmd >/dev/null 2>&1 && firewall-cmd --state >/dev/null 2>&1; then
    firewall-cmd --permanent --add-port="$PORT/udp" >/dev/null && firewall-cmd --reload >/dev/null
fi
# (Oracle Cloud's Ubuntu images reject everything not allowed in iptables)
if command -v iptables >/dev/null 2>&1 && iptables -S INPUT 2>/dev/null | grep -q -- "-j REJECT" &&
    ! iptables -C INPUT -p udp --dport "$PORT" -j ACCEPT 2>/dev/null; then
    iptables -I INPUT -p udp --dport "$PORT" -j ACCEPT
    command -v netfilter-persistent >/dev/null 2>&1 && netfilter-persistent save >/dev/null 2>&1 || true
fi

systemctl daemon-reload
systemctl enable --now vegaslink-relay >/dev/null 2>&1
sleep 1
if ! systemctl is-active --quiet vegaslink-relay; then
    echo "The relay didn't start - see:  journalctl -u vegaslink-relay -n 30"
    exit 1
fi

IP=$(curl -4 -s --max-time 5 https://api.ipify.org 2>/dev/null || true)
[ -n "$IP" ] || IP=$(curl -4 -s --max-time 5 https://ifconfig.me 2>/dev/null || true)
[ -n "$IP" ] || IP="<this server's public IPv4 address>"

cat <<EOF

The VegasLink relay is running on UDP $PORT.

--- On the console (RGH), in Hdd:\\vegaslink\\ - one line each, nothing else:
    relay.txt   $IP:$PORT
    key.txt     $KEY
    secret.txt  $SECRET

--- On each PC, in vegaslink.env next to VegasLink.exe:
    VEGAS_BRIDGE=1
    VEGAS_BRIDGE_ADDRESS=$IP:$PORT
    VEGAS_BRIDGE_KEY=$KEY

The secret is only for consoles that host - don't give it to PC players.
To see these again:  sudo cat $CONF
Live log:            journalctl -u vegaslink-relay -f
EOF
