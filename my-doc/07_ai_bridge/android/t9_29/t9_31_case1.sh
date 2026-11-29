#!/system/bin/sh
# T9-31 场景 1：真实语音（原厂 TTS 念出来，麦克风自听）驱动 ASR -> Hook -> Worker -> music.play
echo "=== pre: procs ==="
ps -A -o PID,ARGS | grep -E "ai_worker|smartapp:core" | grep -v grep
echo
logcat -c 2>/dev/null || true
echo "=== speak ==="
sh /data/local/tmp/t931_speak.sh "天猫精灵播放周杰伦的晴天" 14
echo
sh /data/local/tmp/t931_capture.sh
