#!/system/bin/sh
# T9-40: inject an intent budget (ms) and restart the worker so the next utterance exercises
# the "model too slow / unavailable -> keyword fallback, never guess" branch.
BUDGET=${1:-300}
CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf
grep -vE '^llm_intent_timeout_ms=' "$CONF" > /data/local/tmp/t940b.conf || true
echo "llm_intent_timeout_ms=$BUDGET" >> /data/local/tmp/t940b.conf
mv -f /data/local/tmp/t940b.conf "$CONF"
chown root:root "$CONF"
chmod 600 "$CONF"
grep -E '^llm_intent_timeout_ms=' "$CONF"

for p in $(ps -A -o PID,ARGS | grep 'ai_worker --work-dir' | grep -v grep | sed 's/^ *//' | cut -d' ' -f1); do
    kill -INT "$p" 2>/dev/null
done
sleep 3
sh /system/tgz02/scripts/run_ai_worker.sh start >/dev/null 2>&1
sleep 2
for p in $(ps -A -o PID,ARGS | grep 'ai_worker --work-dir' | grep -v grep | sed 's/^ *//' | cut -d' ' -f1); do
    echo "worker restarted pid=$p"
done
