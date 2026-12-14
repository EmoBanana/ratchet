#!/bin/sh
# Ratchet host demo: start the simulated drive and the gate (Linux/macOS).
# Usage: demo/start.sh [build-dir]      then, in other terminals:
#   build/ratchet-console                  live screen (operator + person)
#   python3 ai/ratchet_ai.py write "..."    the AI rule writer (--mock offline)
# Stop with demo/stop.sh.
set -e
B=${1:-build}
STATE=${RATCHET_STATE:-./ratchet-state}
KEYS=${RATCHET_KEYS:-./keys}
[ -x "$B/ratchetd" ] || { echo "build first: make"; exit 1; }
[ -f "$KEYS/supervisor.pub" ] || "$B/ratchetctl" keygen "$KEYS"
"$B/ratchet-motor" > /tmp/ratchet-motor.log 2>&1 &
echo $! > /tmp/ratchet-motor.pid
sleep 0.2
rm -f /tmp/ratchet-stop
# keep the gate running: if it dies, start it again (on QNX, HAM does this)
( while :; do
    "$B/ratchetd" --state "$STATE" --supervisor-key "$KEYS/supervisor.pub" >> /tmp/ratchetd.log 2>&1 || true
    [ -f /tmp/ratchet-stop ] && break
    echo "$(date +%T) gate exited; restarting" >> /tmp/ratchetd.log
    sleep 0.5
  done ) &
echo $! > /tmp/ratchet-keepalive.pid
sleep 0.3
"$B/ratchetctl" status
