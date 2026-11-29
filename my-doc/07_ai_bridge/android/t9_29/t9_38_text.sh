#!/system/bin/sh
# T9-38: the last few final ASR texts (only factory_talk.log has the text).
D=/data/local/tmp/t5_bridge/ai_worker
N=${1:-4}
echo "=== last $N finals ==="
grep -a "isFinished = 1" $D/factory_talk.log | tail -$N | sed 's/.*onStream:641[^t]*//'
echo
echo "=== last skill routes ==="
grep -a "route=skill" $D/ai_worker.log | tail -3
echo
echo "=== last music skill lines ==="
grep -a "skill music" $D/ai_worker.log | tail -3
