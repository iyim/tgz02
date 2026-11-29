#!/system/bin/sh
echo "=== guard continuity state after reboot ==="
logcat -d -s tgt:V 2>/dev/null | grep -aE "continuity" | tail -6
echo
echo "=== worker continuity config in effect ==="
grep -aE "session: enabled|continuous" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -3
echo
echo "=== nlu takeover (boot script) ==="
tail -3 /data/local/tmp/t8/nlu_boot.log
