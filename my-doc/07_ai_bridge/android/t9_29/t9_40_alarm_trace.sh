#!/system/bin/sh
# T9-40: everything the factory logged for the alarm session (what did it answer?)
S=${1:-1968372}
echo "=== all factory log lines for session $S (text-bearing ones) ==="
logcat -d 2>/dev/null | grep -a "$S" | grep -aE "text =|text=|Tts|tts|play|speak|闹钟|alarm" \
  | sed 's/^.*JNI_AILABS //' | cut -c1-180 | head -20
echo
echo "=== genie alarms (its own storage?) ==="
ls -l /data/data/com.alibaba.ailabs.genie.smartapp/databases 2>/dev/null | head -8
ls -l /data/data/com.alibaba.ailabs.genie.smartapp/shared_prefs 2>/dev/null | head -8
