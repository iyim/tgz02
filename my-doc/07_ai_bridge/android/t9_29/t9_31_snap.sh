#!/system/bin/sh
# T9-31：取一次场景证据（owner/evid/决策/执行/音乐）
FROM="${1:-1}"
echo "=== ack (last decisions) ==="
cat /data/misc/tgz02/ownership.ack.json 2>/dev/null
echo
echo "=== hook decisions ==="
logcat -d -s tgl:V 2>/dev/null | grep -a "ownership note" | tail -4
echo
echo "=== worker (new lines) ==="
tail -n +"$FROM" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | grep -aE "ownership|route=|skill ok|factory wake" | tail -12
echo
echo "=== music ==="
logcat -d 2>/dev/null | grep -aE "T925MUSIC|playing:" | tail -4
