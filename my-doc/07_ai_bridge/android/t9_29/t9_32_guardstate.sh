#!/system/bin/sh
echo "=== guard config line ==="
logcat -d -s tgt:V 2>/dev/null | grep -aE "renew: conf|continuity: armed|continuity: disabled" | tail -3
echo
echo "=== is the guard injected? ==="
logcat -d -s tgt:V 2>/dev/null | tail -4
echo
echo "=== any startTalk/continuity activity in the last 2 min ==="
logcat -d -s tgt:V 2>/dev/null | grep -aE "startTalk|auto-after-tts|onTtsStart" | tail -6
