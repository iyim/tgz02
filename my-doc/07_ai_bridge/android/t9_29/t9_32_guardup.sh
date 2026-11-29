#!/system/bin/sh
echo "=== ttsguard supervisor log ==="
tail -4 /data/local/tmp/t7/ttsguard.sup.log 2>/dev/null
echo
echo "=== guard log file (if any) ==="
ls -l /data/local/tmp/t7/ 2>/dev/null | head -8
echo
echo "=== tgt tag lines (any) ==="
logcat -d -s tgt:V 2>/dev/null | tail -5
