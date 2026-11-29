#!/system/bin/sh
# T9-40-R1: the only llm lines left in the log are the ones from before the switch-off.
LOG=/data/local/tmp/t5_bridge/ai_worker/ai_worker.log
grep -a "llm intent" $LOG | tail -4 | cut -c1-140
echo "--- count of llm lines AFTER 12:23:20 ---"
grep -a "llm intent" $LOG | grep -avE "T12:2[0-3]:" | wc -l
