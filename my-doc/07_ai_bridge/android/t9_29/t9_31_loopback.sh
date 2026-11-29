#!/system/bin/sh
# T9-31：分两步念（先唤醒词、再指令），看原厂 KWS 会不会被自播触发
logcat -c 2>/dev/null || true
echo "=== step 1: wake word only ==="
sh /data/local/tmp/t931_speak.sh "天猫精灵" 5
echo "=== any KWS/ASR activity? ==="
logcat -d 2>/dev/null | grep -aiE "onWakeup|wakeup|kws|XEngine|onStartTalk|asr" | tail -12
echo
echo "=== step 2: command only ==="
sh /data/local/tmp/t931_speak.sh "播放周杰伦的晴天" 8
echo "=== decisions ==="
logcat -d -s tgl:V 2>/dev/null | grep -a "ownership note" | tail -5
echo "=== worker asr lines ==="
grep -a "asr_final\|ownership chain\|route=" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -6
