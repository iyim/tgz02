#!/system/bin/sh
Q=/data/local/tmp/t5_bridge/tts
echo "=== our say item ==="
ls -l $Q/queue | tail -5
ls -l $Q/inflight 2>/dev/null | tail -3
ls -l $Q/done 2>/dev/null | tail -5
echo "=== grep our event id in logs ==="
logcat -d 2>/dev/null | grep -a "say-1795911944" | head -10
echo "=== tts exec / guard activity ==="
logcat -d 2>/dev/null | grep -aE "TtsExec|tgt |t6b|AIW" | tail -15
echo "=== play state ==="
cat /data/local/tmp/t5_bridge/tts/play.public.json 2>/dev/null
echo
echo "=== worker tail ==="
tail -12 /data/local/tmp/t5_bridge/ai_worker/ai_worker.log
