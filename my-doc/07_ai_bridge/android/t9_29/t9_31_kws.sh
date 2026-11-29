#!/system/bin/sh
echo "=== wakeup / asr engine state during TTS loopback ==="
logcat -d 2>/dev/null | grep -aE "UnconvWakeupManager|CloudASRManager|onWakeup" | tail -8
echo
echo "=== factory talk tap (worker view) ==="
grep -a "factory wake\|factory stop talk" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -4
echo
echo "=== tts queue done (recent) ==="
find /data/local/tmp/t5_bridge/tts/done -name "*.ok" -mmin -10 2>/dev/null | tail -6
