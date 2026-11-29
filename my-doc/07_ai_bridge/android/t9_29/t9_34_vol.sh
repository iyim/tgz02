#!/system/bin/sh
echo "=== our guard log ==="
logcat -d 2>/dev/null | grep -a T925MUSIC | tail -12
echo
echo "=== factory volume calls ==="
logcat -d 2>/dev/null | grep -aE "setStreamVolume|adjustStreamVolume|adjustSuggestedStreamVolume" | tail -12
echo
echo "=== worker volume routes ==="
grep -a "intent=volume" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -4
echo
echo "=== current ==="
dumpsys audio 2>/dev/null | grep -A4 STREAM_MUSIC | grep -a Current
