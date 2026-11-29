#!/system/bin/sh
# T9-40: what the factory did with the alarm utterance (text/TTS/NLU), last few sessions.
D=/data/local/tmp/t5_bridge/ai_worker
echo "=== last 3 ASR finals ==="
grep -a "isFinished = 1" $D/factory_talk.log | tail -3 | sed 's/.*onStream:641[^t]*//' | cut -c1-120
echo
echo "=== NLU results (last 6) ==="
grep -a "onNlpResult" $D/factory_talk.log | tail -6 | sed 's/.*SessionManager.cpp/.../' | cut -c1-140
echo
echo "=== TTS starts from the factory process (last 8) ==="
grep -aE "ttsStatus|onTts|tts" $D/factory_talk.log | tail -8 | sed 's/.*SessionManager.cpp/.../' | cut -c1-160
echo
echo "=== guard: what we allowed/dropped (last 8) ==="
logcat -d -s tgt:V 2>/dev/null | grep -a onTtsStart | tail -8 | cut -c1-170
