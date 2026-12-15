#!/bin/sh
# Restart Ratchet on the QNX target, from the Mac or the build box, so every
# demo take starts the same way.
# Usage: demo/qnx-restart.sh [TARGET] [--keep-rules]
#   TARGET is an ssh host with Ratchet in /data/ratchet (default: qnx, the
#   ~/.ssh/config entry from docs/QNX_BUILD.md section 8).
# It stops the gate, its restart loop and the drive, clears the saved rules
# (unless --keep-rules), then starts the drive and the gate again with the
# restart loop from docs/QNX_BUILD.md section 6.2. Logs on the target:
# /tmp/motor.log and /tmp/gate.log.
# SPDX-License-Identifier: MIT
set -e
TARGET=qnx
KEEP=0
for a in "$@"; do
    case "$a" in
        --keep-rules) KEEP=1 ;;
        -h|--help) sed -n '2,11p' "$0"; exit 0 ;;
        *) TARGET=$a ;;
    esac
done

ssh "$TARGET" "KEEP=$KEEP sh -s" <<'EOF'
D=/data/ratchet
cd $D || { echo "no Ratchet in $D on the target" >&2; exit 1; }
running() { pidin -F "%N" | awk '$1=="ratchetd" || $1=="ratchet-motor" {f=1} END {exit !f}'; }

# the restart loop is the shell that started the gate: stop it first, then the rest
pidin -F "%a %e %N" | awk '{name[$1]=$3; parent[$1]=$2}
    END {for (p in name) if (name[p]=="ratchetd" && name[parent[p]]=="sh") print parent[p]}' |
    while read p; do kill "$p"; done
slay ratchetd >/dev/null 2>&1
slay ratchet-motor >/dev/null 2>&1
n=0
while running; do
    sleep 1; n=$((n + 1))
    [ $n -lt 10 ] || { echo "the gate or the drive won't stop" >&2; exit 1; }
done

if [ "$KEEP" = 1 ]; then echo "keeping the saved rules"
else rm -rf state && mkdir state && echo "saved rules cleared"; fi

nohup ./ratchet-motor --owner-uid 0 > /tmp/motor.log 2>&1 < /dev/null &
sleep 1
nohup sh -c "while true; do $D/ratchetd --state $D/state --supervisor-key $D/keys/supervisor.pub; echo gate exited, restarting; sleep 1; done" > /tmp/gate.log 2>&1 < /dev/null &
n=0
until ./ratchetctl status > /dev/null 2>&1; do
    sleep 1; n=$((n + 1))
    [ $n -lt 15 ] || { echo "the gate did not come up; see /tmp/gate.log" >&2; cat /tmp/gate.log >&2; exit 1; }
done
cat /tmp/motor.log /tmp/gate.log
./ratchetctl list
EOF
