#!/system/bin/sh
echo "=== worker routes (last 8) ==="
grep -aE "route=(skill|native|ai)" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -8
echo
echo "=== factory wake events (last 6) ==="
grep -a "factory wake" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -6
echo
echo "=== guard (last 6) ==="
logcat -d -s tgt:V 2>/dev/null | tail -6
echo
echo "=== volume hint file ==="
cat /data/local/tmp/t9_ui/voice_volume.public.json 2>/dev/null || echo "(absent)"
echo
echo "=== current vol ==="
dumpsys audio 2>/dev/null | grep -A4 STREAM_MUSIC | grep -a Current
