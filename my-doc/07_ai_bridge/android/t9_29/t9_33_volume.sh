#!/system/bin/sh
# 复现：音乐播放中说"把音量调到 30"，看四件事：
#   1) 语音到没到 worker（route=native volume.set）
#   2) 原厂回没回答（守卫 ALLOW/DROP）
#   3) 我们的音量守卫有没有把它拉回去（T925MUSIC volume guard）
#   4) 实际 STREAM_MUSIC 值
echo "=== before: stream volume ==="
dumpsys audio 2>/dev/null | grep -aA3 "STREAM_MUSIC" | head -6
echo
echo "=== worker (new lines) ==="
tail -n +"${1:-1}" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | grep -aE "route=|ownership|skill ok" | tail -8
echo
echo "=== guard (tgt) ==="
logcat -d -s tgt:V 2>/dev/null | grep -aE "onTtsStart|allow-listed|DROP" | tail -6
echo
echo "=== our music volume guard ==="
logcat -d 2>/dev/null | grep -a "T925MUSIC" | grep -aiE "volume|guard|target" | tail -8
echo
echo "=== after: stream volume ==="
dumpsys audio 2>/dev/null | grep -aA3 "STREAM_MUSIC" | head -6
