#!/system/bin/sh
EV="$1"
echo "=== worker lines for $EV ==="
grep -a "$EV" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -8
echo
echo "=== route=native count for this event (must be 0) ==="
grep -ac "route=native.*$EV" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log || true
echo
echo "=== ack ==="
cat /data/misc/tgz02/ownership.ack.json
