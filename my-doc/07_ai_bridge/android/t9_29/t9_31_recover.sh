#!/system/bin/sh
echo "=== listen hold file ==="
cat /data/local/tmp/t7/listen_hold 2>/dev/null || echo "(none)"
echo
echo "=== kill :core (system will restart it) and watch wake engine ==="
PID=$(ps -A -o PID,ARGS | grep "smartapp:core" | grep -v grep | awk '{print $1}')
echo "core pid=$PID"
logcat -c 2>/dev/null || true
kill $PID
sleep 12
echo "=== after restart ==="
ps -A -o PID,ARGS | grep "smartapp:core" | grep -v grep
logcat -d 2>/dev/null | grep -aE "UnconvWakeupManager|onWakeup|tg_hook_install|libtg_hook|ownership rx" | tail -12
