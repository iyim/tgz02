#!/system/bin/sh
# T9-40-R1: why did a music command not reach the worker? Look at inbox + ownership + gate.
LOG=/data/local/tmp/t5_bridge/ai_worker/ai_worker.log
echo "=== recent ownership / gate lines ==="
grep -aE "ownership|own_|gate" $LOG | tail -8 | cut -c1-180
echo
echo "=== inbox (newest 5) ==="
ls -lt /data/local/tmp/t9_ui/inbox 2>/dev/null | head -6
echo
echo "=== ownership.ack decisions (tail) ==="
tail -c 600 /data/misc/tgz02/ownership.ack.json 2>/dev/null; echo
echo
echo "=== ownership.json ==="
cat /data/misc/tgz02/ownership.json 2>/dev/null | cut -c1-400; echo
