#!/system/bin/sh
# T9-36: dump the audio event log around the last voice interaction (volume / duck evidence).
FROM=${1:-10:02:15}
TO=${2:-10:02:40}
dumpsys audio > /data/local/tmp/t9_36_audio.txt 2>/dev/null
echo "=== audio events $FROM .. $TO ==="
grep -aE "10:0|setStreamVolume|adjustSuggestedStreamVolume|Audio Focus" /data/local/tmp/t9_36_audio.txt \
  | grep -aE "$FROM|$TO|setStreamVolume|adjustSuggested" | tail -40
echo
echo "=== focus stack ==="
sed -n '/Audio Focus stack/,/^$/p' /data/local/tmp/t9_36_audio.txt | head -10
echo
echo "=== STREAM_MUSIC ==="
sed -n '/STREAM_MUSIC/,/STREAM_ALARM/p' /data/local/tmp/t9_36_audio.txt | head -8
