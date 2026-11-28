#!/system/bin/sh
echo "=== deployed binaries (/system) ==="
md5sum /system/tgz02/bin/ai_worker /system/tgz02/lib/libtg_hook.so
echo
echo "=== processes ==="
ps -A -o PID,ARGS | grep -E "ai_worker|tgb_bridge|tg_supervisor" | grep -v grep
echo
echo "=== ownership dir ==="
ls -l /data/misc/tgz02
echo
echo "=== ownership.json (worker -> hook) ==="
cat /data/misc/tgz02/ownership.json 2>/dev/null || echo "(absent)"
echo
echo "=== ownership.ack.json (hook -> worker) ==="
cat /data/misc/tgz02/ownership.ack.json 2>/dev/null || echo "(absent)"
echo
echo "=== hook log (ownership rx) ==="
logcat -d -s tgl:V 2>/dev/null | grep -i "ownership" | tail -12
echo
echo "=== worker log (ownership/registry) ==="
for f in /data/local/tmp/t5_bridge/ai_worker/ai_worker.log /data/adb/tgz02/ai_worker.log; do
  [ -f "$f" ] && echo "--- $f" && grep -E "ownership|registry: enabled|registry:" "$f" | tail -12
done
