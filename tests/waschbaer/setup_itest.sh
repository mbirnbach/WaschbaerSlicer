#!/bin/bash
# Waschbaer Slicer: local stand-ins for a Bambu printer, for test_lan_agent.
# Needs root (vsftpd on port 990, a local "bblp" user), mosquitto, mosquitto-clients, vsftpd, openssl.
# Usage: sudo tests/waschbaer/setup_itest.sh [workdir]   (default /tmp/waschbaer_itest)
set -euo pipefail
W=${1:-/tmp/waschbaer_itest}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$W/ftproot" /var/run/vsftpd/empty
chmod 777 "$W/ftproot"
cd "$W"
for n in "" 2; do
  [ -f "cert$n.pem" ] || openssl req -x509 -newkey rsa:2048 -nodes -keyout "key$n.pem" -out "cert$n.pem" -days 7 -subj "/CN=SN123" 2>/dev/null
  chmod 644 "key$n.pem"
done
mosquitto_passwd -c -b passwd bblp 12345678
chmod 644 passwd   # mosquitto drops to its own user; test-only credentials
rm -rf "$W/cfg" "$W/ftproot"/*
id bblp >/dev/null 2>&1 || useradd -M -d "$W/ftproot" bblp
echo 'bblp:12345678' | chpasswd
sed "s#@W@#$W#g" "$HERE/mosquitto.conf.in" > mosq.conf
sed "s#@W@#$W#g; s#cert.pem#cert2.pem#; s#key.pem#key2.pem#" "$HERE/mosquitto.conf.in" > mosq_otherkey.conf
sed "s#@W@#$W#g" "$HERE/vsftpd.conf.in" > vsftpd.conf
pkill -f "mosquitto -c $W" 2>/dev/null || true
pkill -f "vsftpd $W" 2>/dev/null || true
mosquitto -c "$W/mosq.conf" > mosq.log 2>&1 &
vsftpd "$W/vsftpd.conf" > vsftpd.log 2>&1 &
sleep 1
WB_CA="$W/cert.pem" "$HERE/fake_printer.sh" > fake.log 2>&1 &
echo "Ready. Run: WASCHBAER_ITEST=1 WASCHBAER_ITEST_FTPROOT=$W/ftproot ./test_lan_agent $W/cfg"
