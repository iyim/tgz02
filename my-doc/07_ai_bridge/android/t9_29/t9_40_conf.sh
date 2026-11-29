#!/system/bin/sh
# T9-40: enable the LLM-first intent stage in worker.conf (idempotent).
set -e
CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf
[ -f "$CONF" ] || { echo "missing $CONF"; exit 2; }

grep -vE '^llm_intent_' "$CONF" > /data/local/tmp/t940.conf || true
cat >> /data/local/tmp/t940.conf <<'EOF'
llm_intent_enabled=1
llm_intent_shadow=0
llm_intent_min_conf=450
llm_intent_timeout_ms=6000
llm_intent_max_ctx=3
EOF
mv -f /data/local/tmp/t940.conf "$CONF"
chown root:root "$CONF"
chmod 600 "$CONF"
echo "=== llm_intent keys ==="
grep -E '^llm_intent_' "$CONF"
echo "=== sanity: other key switches ==="
grep -E '^(skill_dispatch|skill_music_enabled|skill_registry_enabled|skill_ownership_enabled|echo_filter)=' "$CONF"
