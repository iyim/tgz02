#!/system/bin/sh
# T9-40: what actually happened for the alarm utterance (session 1968337)?
D=/data/local/tmp/t5_bridge/ai_worker
S=1968337
echo "=== ASR final text / NLU / TTS for session $S ==="
grep -a "sessionId = $S" $D/factory_talk.log | grep -aE "onStream:641|onNlpResult|tts|Tts|exitTalk" \
  | sed 's/.*SessionManager.cpp/.../' | cut -c1-170 | head -20
echo
echo "=== router lines for that event ==="
grep -a "t6-1070-1968337-g4" $D/ai_worker.log | cut -c1-190
echo
echo "=== any alarm the factory/deskclock scheduled? ==="
dumpsys alarm 2>/dev/null | grep -aE "RTC_WAKEUP|ELAPSED_WAKEUP" | grep -aiE "alarm|clock|genie|tgz02" | head -12
echo
echo "=== packages that own alarms ==="
dumpsys alarm 2>/dev/null | sed -n '/Batch{/,$p' | grep -aoE "pkg [a-z0-9._]+" | sort -u | head -20
