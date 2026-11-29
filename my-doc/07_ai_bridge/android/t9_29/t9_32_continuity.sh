#!/system/bin/sh
# 查最近一次"语音点歌"之后，续听是谁开的：worker 的 continuity/re-listen 记录 + 守卫(tgt)的 hold 判定
echo "=== worker: music + continuity + dialog (last 40 relevant) ==="
grep -aE "skill music|listen hold|continuity|re-listen|native command|dialog closed|factory wake|factory stop talk" \
     /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -30
echo
echo "=== listen_hold file ==="
cat /data/local/tmp/t5_bridge/ai_worker/listen_hold 2>/dev/null || echo "(absent)"
echo
echo "=== continuity req file ==="
ls -l /data/local/tmp/t7/continuity.req 2>/dev/null
cat /data/local/tmp/t7/continuity.req 2>/dev/null
echo
echo "=== guard (tgt) continuity decisions ==="
logcat -d -s tgt:V 2>/dev/null | grep -aE "continuity|hold|ALLOW|DROP" | tail -15
