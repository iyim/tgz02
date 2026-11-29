#!/system/bin/sh
echo "=== dialog state (worker) ==="
grep -o '"dialog":{[^}]*}' /data/local/tmp/t9_ui/status.public.json 2>/dev/null
echo
echo "=== stream volume samples (5s apart) ==="
for i in 1 2 3; do
  dumpsys audio 2>/dev/null | grep -A4 STREAM_MUSIC | grep -a "Current:"
  sleep 3
done
echo
echo "=== app process ==="
ps -A -o PID,ARGS | grep com.tgz02.voice | grep -v grep | head -3
echo
echo "=== last T925MUSIC lines ==="
logcat -d 2>/dev/null | grep -a T925MUSIC | tail -6
