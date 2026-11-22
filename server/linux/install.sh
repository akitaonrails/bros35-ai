#!/bin/sh
# Installs bros35-server as a systemd service on Linux (docs/server.md, "On Linux as a service"). Run as root:
#
#   sudo sh server/linux/install.sh <the built bros35-server> [the network let in: 192.168.1.0/24, or any]
#
# - a system user "bros35" for it (no login), the program in /opt/bros35-server, the service
#   (bros35-server.service next to this script), started now and at every boot;
# - ufw, if it's on: TCP 42400-42401 opened to that network only (any: to everyone - the internet, once the router
#   forwards them);
# - the user running sudo may replace the program (/opt/bros35-server is theirs) and start, stop and restart the
#   service without a password (/etc/sudoers.d/bros35-server), so updates over SSH need nothing more. The program
#   runs as "bros35", which may do less than that user: owning its file gives nobody more than they had.
#
# Running it again updates the service and the program. Uninstalling: docs/server.md.
set -eu
[ "$(id -u)" = 0 ] || { echo "run it with sudo"; exit 1; }
BIN=${1:?give the built bros35-server}
NET=${2:-}
HERE=$(cd "$(dirname "$0")" && pwd)
OWNER=${SUDO_USER:-root}

"$BIN" --selftest >/dev/null || { echo "$BIN fails its self-test: not installed"; exit 1; }
id bros35 >/dev/null 2>&1 || useradd --system --no-create-home --home-dir /var/lib/bros35-server \
    --shell /usr/sbin/nologin bros35
install -d -o "$OWNER" -g "$OWNER" -m 755 /opt/bros35-server
install -o "$OWNER" -g "$OWNER" -m 755 "$BIN" /opt/bros35-server/bros35-server
install -o root -g root -m 644 "$HERE/bros35-server.service" /etc/systemd/system/bros35-server.service

if [ "$OWNER" != root ]; then
    SC=$(command -v systemctl)
    RULE=/etc/sudoers.d/bros35-server
    printf '%s ALL=(root) NOPASSWD: %s start bros35-server, %s stop bros35-server, %s restart bros35-server\n' \
        "$OWNER" "$SC" "$SC" "$SC" > "$RULE.new"
    chmod 440 "$RULE.new"
    if visudo -cf "$RULE.new" >/dev/null; then mv "$RULE.new" "$RULE"
    else rm -f "$RULE.new"; echo "(the sudo rule didn't check out: restarting the service will ask for a password)"; fi
fi

if command -v ufw >/dev/null && ufw status | grep -q "Status: active"; then
    if [ "$NET" = any ]; then ufw allow 42400:42401/tcp comment bros35-server
    elif [ -n "$NET" ]; then ufw allow from "$NET" to any port 42400:42401 proto tcp comment bros35-server
    else echo "(ufw is on and no network was given: other computers can't reach the server yet)"; fi
fi

systemctl daemon-reload
systemctl enable bros35-server 2>/dev/null
systemctl restart bros35-server
sleep 1
systemctl --no-pager --lines=4 status bros35-server || true
