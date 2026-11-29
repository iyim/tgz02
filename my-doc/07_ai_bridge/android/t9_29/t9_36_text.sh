#!/system/bin/sh
# T9-36: the exact ASR text the factory produced for a session (text only lives here).
D=/data/local/tmp/t5_bridge/ai_worker/factory_talk.log
S=${1:-1969327}
echo "=== asr text / tts for session $S ==="
grep -a "sessionId = $S" $D | grep -aE "onStream:641|onNlpResult|tts|Tts" | sed 's/.*SessionManager.cpp/.../' | head -20
echo
echo "=== all onStream finals in the last minute ==="
grep -a "isFinished = 1" $D | tail -6 | sed 's/.*SessionManager.cpp/.../'
