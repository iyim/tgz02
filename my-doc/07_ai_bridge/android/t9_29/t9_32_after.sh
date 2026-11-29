#!/system/bin/sh
N="${1:-1}"
echo "=== worker (new lines) ==="
tail -n +"$N" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | grep -aE "ownership|route=|skill ok|listen hold|dialog" | tail -10
echo
echo "=== guard: continuation activity (should be none) ==="
logcat -d -s tgt:V 2>/dev/null | grep -aE "auto-after-tts|startTalk|hold active|continuity:" | tail -5
echo
echo "=== music ==="
logcat -d 2>/dev/null | grep -a "T925MUSIC" | tail -3
echo
echo "=== ack ==="
cat /data/misc/tgz02/ownership.ack.json 2>/dev/null
