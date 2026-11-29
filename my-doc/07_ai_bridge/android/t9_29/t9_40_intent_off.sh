#!/system/bin/sh
# T9-40-R1: turn the LLM intent stage OFF (keyword routing is the only path again).
# The code stays in the tree (llm_intent.[ch]); this is a switch, not a removal.
CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf
grep -vE '^llm_intent_' "$CONF" > /data/local/tmp/t940off.conf || true
cat >> /data/local/tmp/t940off.conf <<'EOF'
llm_intent_enabled=0
llm_intent_shadow=0
llm_intent_min_conf=450
llm_intent_timeout_ms=6000
llm_intent_max_ctx=3
EOF
mv -f /data/local/tmp/t940off.conf "$CONF"
chown root:root "$CONF"
chmod 600 "$CONF"

echo "=== llm_intent keys ==="
grep -E '^llm_intent_' "$CONF"

for p in $(ps -A -o PID,ARGS | grep 'ai_worker --work-dir' | grep -v grep | sed 's/^ *//' | cut -d' ' -f1); do
    kill -INT "$p" 2>/dev/null
done
sleep 3
sh /system/tgz02/scripts/run_ai_worker.sh start >/dev/null 2>&1
sleep 2
for p in $(ps -A -o PID,ARGS | grep 'ai_worker --work-dir' | grep -v grep | sed 's/^ *//' | cut -d' ' -f1); do
    echo "worker restarted pid=$p"
done
