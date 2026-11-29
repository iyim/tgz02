#!/system/bin/sh
echo "=== after reboot: conf ==="
grep -E '^(echo_filter|skill_registry_enabled|skill_registry_shadow|skill_ownership_enabled)=' /data/local/tmp/t5_bridge/ai_worker/worker.conf
echo "=== ownership dir (should be empty: ownership off) ==="
ls -l /data/misc/tgz02
echo "=== worker up? ==="
ps -A -o PID,ARGS | grep ai_worker | grep -v grep
echo "=== worker startup lines ==="
grep -aE "registry: enabled|ownership:" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -4
echo "=== wake engine ==="
logcat -d 2>/dev/null | grep -a "UnconvWakeupManager" | tail -2
