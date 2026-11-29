#!/system/bin/sh
# T9-36: where does /system come from, and what is the Magisk module state?
echo "=== /system mount ==="
mount | grep -E " /system | /system/" | head -8
echo
echo "=== module dir ==="
MOD=/data/adb/modules/t9_25_music
ls -l $MOD/system/tgz02/bin/ 2>/dev/null
ls -l $MOD/system/tgz02/lib/ 2>/dev/null
echo
echo "=== module flags ==="
ls -l $MOD 2>/dev/null | head -12
echo
echo "=== md5 image vs module ==="
md5sum /system/tgz02/bin/ai_worker $MOD/system/tgz02/bin/ai_worker 2>/dev/null
echo
echo "=== running worker ==="
for p in $(ps -A -o PID,ARGS | grep 'ai_worker --work-dir' | grep -v grep | sed 's/^ *//' | cut -d' ' -f1); do
  echo "pid $p exe=$(readlink /proc/$p/exe)"
  md5sum /proc/$p/exe 2>/dev/null
done
