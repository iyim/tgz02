#!/system/bin/sh
# T9-40-R1: prove the LLM intent stage is not being called any more, and show the keyword latency.
LOG=/data/local/tmp/t5_bridge/ai_worker/ai_worker.log
echo "=== llm intent lines since the restart (should be 0) ==="
grep -a "llm intent" $LOG | grep -aE "12:2[3-9]|12:3[0-9]|1[3-9]:" | wc -l
echo
echo "=== keyword routing, newest events ==="
grep -aE "route=skill|route=native|skill ok" $LOG | tail -6 | cut -c1-170
echo
echo "=== per-command skill cost (took=) ==="
grep -a "skill ok" $LOG | tail -6 | sed 's/.*skill ok/skill ok/' | cut -c1-90
