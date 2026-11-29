#!/system/bin/sh
# T9-36: what did the assistant hear and who answered? (text is not echoed, only intent/bytes)
N=${1:-20}
LOG=/data/local/tmp/t5_bridge/ai_worker/ai_worker.log
echo "=== last $N asr/route lines ==="
grep -aE "asr_final|route=(native|skill|ai)|note:" "$LOG" | tail -"$N"
echo
echo "=== volume-related (factory answers it) ==="
grep -aE "intent=volume|rule=volume" "$LOG" | tail -6
echo
echo "=== wake (last 4) ==="
grep -a "factory wake" "$LOG" | tail -4
