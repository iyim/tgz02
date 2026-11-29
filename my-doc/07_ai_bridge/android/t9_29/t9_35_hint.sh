#!/system/bin/sh
F=/data/local/tmp/t9_ui/voice_volume.public.json
echo "=== hint file ==="
ls -l "$F" 2>/dev/null || echo "(absent)"
cat "$F" 2>/dev/null
echo
echo "=== worker hint log ==="
grep -a "volume hint" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -4
echo
echo "=== app hint log ==="
logcat -d 2>/dev/null | grep -a "volume hint" | tail -4
echo
echo "=== app volume lines ==="
logcat -d 2>/dev/null | grep -a T925MUSIC | grep -aiE "hint|restored|adopted|volume" | tail -6
