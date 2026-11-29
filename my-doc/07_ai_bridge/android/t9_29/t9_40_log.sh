#!/system/bin/sh
# T9-40: tail of the intent chain (llm/model/skill/route) -- no raw ASR text, no keys.
LOG=/data/local/tmp/t5_bridge/ai_worker/ai_worker.log
N=${1:-14}
echo "=== llm / skill / route (last $N) ==="
grep -aE "llm intent|route=skill|route=native|skill music|model call failed" $LOG | tail -$N | cut -c1-200
echo
echo "=== last ASR finals (text lives only in factory_talk.log) ==="
grep -a "isFinished = 1" /data/local/tmp/t5_bridge/ai_worker/factory_talk.log | tail -3 \
  | sed 's/.*SessionManager.cpp/.../' | cut -c1-160
