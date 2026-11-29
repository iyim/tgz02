#!/system/bin/sh
# T9-36: find the actual text of one event (debug only; the app never logs text to status).
EV=$1
D=/data/local/tmp/t5_bridge/ai_worker
echo "=== dir ==="
ls -l $D | head -20
echo
echo "=== grep event $EV in state files ==="
grep -ral "$EV" $D 2>/dev/null | head -10
echo
echo "=== last asr_final lines (worker keeps a short backlog) ==="
grep -a "asr_final" $D/ai_worker.log | tail -3
echo
echo "=== pend / context json ==="
for f in $D/context.json $D/pend.json $D/last_event.json; do
  [ -f "$f" ] && { echo "--- $f ---"; head -c 600 "$f"; echo; }
done
