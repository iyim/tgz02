#!/system/bin/sh
echo "=== boot script log ==="
tail -10 /data/local/tmp/t8/nlu_boot.log 2>/dev/null
echo
echo "=== boot script process ==="
ps -A -o PID,ARGS | grep 25_nlu | grep -v grep
echo
P=$(ps -A -o PID,ARGS | grep "com.alibaba.ailabs.genie.smartapp:core" | grep -v tg_supervisor | grep -v grep | sed -n 's/^ *\([0-9]*\).*/\1/p' | head -1)
echo "core pid=$P"
/system/tgz02/bin/tg_injector --pid "$P" --so /system/tgz02/lib/libtg_hook.so --nlu-status 2>/dev/null | grep -E "nlu hook_installed|nlu stats" | head -2
