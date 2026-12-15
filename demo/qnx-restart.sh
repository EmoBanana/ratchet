#!/bin/sh
# Restart Ratchet on the QNX target, from the Mac or the build box, so every
# demo take starts the same way.
# Usage: demo/qnx-restart.sh [TARGET] [--keep-rules] [--no-ham]
#   TARGET is an ssh host with Ratchet in /data/ratchet (default: qnx, the
#   ~/.ssh/config entry from docs/QNX_BUILD.md section 8).
# It stops HAM, the gate (or its restart loop) and the drive, clears the
# saved rules (unless --keep-rules), then starts the drive and the gate
# again. QNX's High Availability Manager keeps the gate alive when its daemon
# is in /data/ratchet/ham (docs/QNX_BUILD.md section 6.2); otherwise, or with
# --no-ham, a restart loop does. Logs on the target: /tmp/motor.log and
# /tmp/gate.log.
# SPDX-License-Identifier: MIT
set -e
TARGET=qnx
KEEP=0
NOHAM=0
for a in "$@"; do
    case "$a" in
        --keep-rules) KEEP=1 ;;
        --no-ham) NOHAM=1 ;;
        -h|--help) sed -n '2,13p' "$0"; exit 0 ;;
        *) TARGET=$a ;;
    esac
done

ssh "$TARGET" "KEEP=$KEEP NOHAM=$NOHAM sh -s" <<'EOF'
D=/data/ratchet
cd $D || { echo "no Ratchet in $D on the target" >&2; exit 1; }
has() { pidin -F "%N" | awk -v want="$*" 'BEGIN {split(want, w, " ")} {for (i in w) if ($1 == w[i]) f=1} END {exit !f}'; }

# HAM would bring the gate straight back, so stop it first
if has ham; then LD_LIBRARY_PATH=$D/ham $D/ham/hamctrl -stop; fi
# a restart loop is the shell that started the gate
pidin -F "%a %e %N" | awk '{name[$1]=$3; parent[$1]=$2}
    END {for (p in name) if (name[p]=="ratchetd" && name[parent[p]]=="sh") print parent[p]}' |
    while read p; do kill "$p"; done
slay ratchetd >/dev/null 2>&1
slay ratchet-motor >/dev/null 2>&1
n=0
while has ham ratchetd ratchet-motor; do
    sleep 1; n=$((n + 1))
    [ $n -lt 10 ] || { echo "HAM, the gate or the drive won't stop" >&2; exit 1; }
done

if [ "$KEEP" = 1 ]; then echo "keeping the saved rules"
else rm -rf state && mkdir state && echo "saved rules cleared"; fi

nohup ./ratchet-motor --owner-uid 0 > /tmp/motor.log 2>&1 < /dev/null &
sleep 1
GATE="$D/ratchetd --state $D/state --supervisor-key $D/keys/supervisor.pub"
if [ "$NOHAM" != 1 ] && [ -x $D/ham/ham ] && [ -x $D/ratchet-ham ]; then
    # the gate inherits HAM's output, so both go to gate.log
    nohup $D/ham/ham > /tmp/gate.log 2>&1 < /dev/null &
    n=0
    until $D/ratchet-ham "$GATE" < /dev/null 2>/dev/null; do
        sleep 1; n=$((n + 1))
        [ $n -lt 10 ] || { echo "HAM did not start; see /tmp/gate.log" >&2; exit 1; }
    done
    keeper="QNX's High Availability Manager"
else
    nohup sh -c "while true; do $GATE; echo gate exited, restarting; sleep 1; done" > /tmp/gate.log 2>&1 < /dev/null &
    keeper="a restart loop"
fi
n=0
until ./ratchetctl status > /dev/null 2>&1; do
    sleep 1; n=$((n + 1))
    [ $n -lt 15 ] || { echo "the gate did not come up; see /tmp/gate.log" >&2; cat /tmp/gate.log >&2; exit 1; }
done
cat /tmp/motor.log /tmp/gate.log
echo "gate kept alive by $keeper"
./ratchetctl list
EOF
