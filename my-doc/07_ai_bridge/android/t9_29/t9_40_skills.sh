#!/system/bin/sh
# T9-40: which skills are switch-on right now, and does our local alarm skill still exist?
CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf
echo "=== skill switches ==="
grep -E '^skill_' $CONF
echo "=== local alarm skill in the binary? ==="
strings /system/tgz02/bin/ai_worker 2>/dev/null | grep -aE "alarm_request|alarm.set|skill alarm" | head -5
echo "=== alarm_request file ==="
ls -l /data/local/tmp/t9_ui/alarm_request.public.json 2>/dev/null || echo "(absent)"
