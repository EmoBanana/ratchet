#!/bin/sh
# Stop the host demo started by demo/start.sh.
touch /tmp/ratchet-stop
for f in /tmp/ratchet-keepalive.pid /tmp/ratchet-motor.pid; do
    [ -f "$f" ] && kill "$(cat "$f")" 2>/dev/null; rm -f "$f"
done
pkill -x ratchetd 2>/dev/null || true
sleep 0.3
rm -f /tmp/ratchet-stop
echo stopped
