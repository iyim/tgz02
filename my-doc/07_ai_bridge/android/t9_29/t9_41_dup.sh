#!/system/bin/sh
# T9-41: did one utterance produce two play commands? (UI shows A then B before it plays)
echo "=== T925MUSIC (last 20) ==="
logcat -d -s T925MUSIC:V 2>/dev/null | grep -a T925MUSIC | tail -20 | cut -c1-160
echo
echo "=== worker: music skill / route (last 12) ==="
grep -aE "route=skill|skill music|skill ok|duplicate" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -12 | cut -c1-170
echo
echo "=== now playing ==="
dumpsys audio 2>/dev/null | grep -a "piid:" | tail -2
