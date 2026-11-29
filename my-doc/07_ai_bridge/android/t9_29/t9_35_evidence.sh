#!/system/bin/sh
echo "=== worker: last 20 routes (09:24-09:27) ==="
grep -aE "route=(skill|native|ai)" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -12
echo
echo "=== factory setStreamVolume (last 10) ==="
logcat -d 2>/dev/null | grep -a "AudioService: setStreamVolume" | tail -10
echo
echo "=== our app volume commands (cmd=vol / volume set / restored) ==="
logcat -d 2>/dev/null | grep -a "T925MUSIC" | grep -aiE "cmd=vol|volume set|restored|adopted" | tail -10
echo
echo "=== current ==="
dumpsys audio 2>/dev/null | grep -A4 STREAM_MUSIC | grep -a Current
