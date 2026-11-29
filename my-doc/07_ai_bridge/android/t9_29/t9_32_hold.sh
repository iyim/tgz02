#!/system/bin/sh
echo "=== guard decisions (hold / auto / ALLOW) ==="
logcat -d -s tgt:V 2>/dev/null | grep -aE "hold|auto|ALLOW|continuity:" | tail -16
echo
echo "=== listen_hold file (monotonic ms) ==="
cat /data/local/tmp/t5_bridge/ai_worker/listen_hold 2>/dev/null || echo "(absent)"
echo "=== uptime (monotonic ms) ==="
cat /proc/uptime
echo
echo "=== worker last music lines ==="
grep -aE "skill music|listen hold|dialog closed|factory wake" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -8
