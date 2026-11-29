#!/system/bin/sh
# T9-40: quick conf + startup check (no quoting games from the host side).
CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf
LOG=/data/local/tmp/t5_bridge/ai_worker/ai_worker.log
echo "=== llm keys in conf ==="
grep -E '^llm_intent' $CONF
echo "=== registry / worker startup ==="
grep -aE "registry:|llm intent" $LOG | tail -8
echo "=== worker pid ==="
ps -A -o PID,ARGS | grep 'ai_worker --work-dir' | grep -v grep
