#!/system/bin/sh
# T9-31：安装并开启 NLU 接管。
# 注意：ps 的输出里"tg_supervisor --name ...smartapp:core"也含这个字符串，
# 必须把它排除，否则会往 supervisor 进程装补丁（libsmartbox.so 不在那儿）。
PID=$(ps -A -o PID,ARGS | grep "com.alibaba.ailabs.genie.smartapp:core" | grep -v tg_supervisor | grep -v grep | sed -n 's/^ *\([0-9]*\).*/\1/p' | head -1)
echo "core pid=$PID"
if [ -z "$PID" ]; then echo "core process not found"; exit 1; fi
/system/tgz02/bin/tg_injector --pid "$PID" --so /system/tgz02/lib/libtg_hook.so --nlu-install 2>&1 | tail -2
/system/tgz02/bin/tg_injector --pid "$PID" --so /system/tgz02/lib/libtg_hook.so --nlu-on 2>&1 | tail -2
sleep 1
/system/tgz02/bin/tg_injector --pid "$PID" --so /system/tgz02/lib/libtg_hook.so --nlu-status 2>&1 | grep -E "nlu hook_installed|nlu stats" | head -2
