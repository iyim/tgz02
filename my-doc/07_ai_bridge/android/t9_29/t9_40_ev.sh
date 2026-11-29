#!/system/bin/sh
# T9-40-R1: follow two specific events all the way through the worker log.
A=${1:-1968457}
B=${2:-1968461}
LOG=/data/local/tmp/t5_bridge/ai_worker/ai_worker.log
for S in $A $B; do
    echo "=== session $S ==="
    grep -a "$S" $LOG | tail -8 | cut -c1-180
    echo
done
