#!/system/bin/sh
echo "=== our music volume lines ==="
logcat -d 2>/dev/null | grep -a "T925MUSIC" | grep -aiE "adopted|volume|target|guard" | tail -8
echo
echo "=== stream volume now ==="
dumpsys audio 2>/dev/null | grep -A5 STREAM_MUSIC | head -6
echo
echo "=== worker volume route (last) ==="
grep -a "intent=volume" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -2
