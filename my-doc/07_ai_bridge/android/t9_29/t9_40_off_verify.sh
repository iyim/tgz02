#!/system/bin/sh
# T9-40-R1: recent routing lines after the LLM stage was switched off.
LOG=/data/local/tmp/t5_bridge/ai_worker/ai_worker.log
echo "=== last 18 route/skill/llm lines ==="
grep -aE "route=|skill ok|llm intent" $LOG | tail -18 | cut -c1-170
echo
echo "=== any llm line at all in this worker run? ==="
grep -ac "llm intent" $LOG
echo
echo "=== music now ==="
logcat -d -s T925MUSIC:V 2>/dev/null | tail -4 | cut -c1-150
