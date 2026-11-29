#!/system/bin/sh
PID=$(ps -A -o PID,ARGS | grep "smartapp:core" | grep -v grep | sed -n 's/^ *\([0-9]*\).*/\1/p' | head -1)
echo "core pid=$PID"
echo "=== nlu boot line ==="
logcat -d -s tgl:V 2>/dev/null | grep -a "nlu boot" | tail -3
echo "=== injector nlu-status ==="
/system/tgz02/bin/tg_injector --pid "$PID" --so /system/tgz02/lib/libtg_hook.so --nlu-status 2>&1 | tail -10
echo "=== recent tgl lines ==="
logcat -d -s tgl:V 2>/dev/null | tail -8
