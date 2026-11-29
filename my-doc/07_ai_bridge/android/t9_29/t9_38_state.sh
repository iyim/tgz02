#!/system/bin/sh
# T9-38: one-shot state dump for the focus/pause/resume regression.
LOG=/data/local/tmp/t5_bridge/ai_worker/ai_worker.log
echo "=== T925MUSIC (last 14) ==="
logcat -d -s T925MUSIC:V 2>/dev/null | grep -a "T925MUSIC" | tail -14
echo
echo "=== player state ==="
dumpsys audio 2>/dev/null | grep -a "piid:" | tail -2
echo
echo "=== STREAM_MUSIC ==="
dumpsys audio 2>/dev/null | sed -n '/STREAM_MUSIC/,/STREAM_ALARM/p' | head -5
echo
echo "=== writes by com.tgz02.voice (must stay 0) ==="
dumpsys audio 2>/dev/null | grep -aE "setStreamVolume.*com.tgz02.voice" | wc -l
echo
echo "=== last routes ==="
grep -aE "route=(skill|native)" $LOG 2>/dev/null | tail -3 | cut -c1-150
