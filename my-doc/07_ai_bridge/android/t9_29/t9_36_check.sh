#!/system/bin/sh
# T9-36: does the player still play, and who touched the volume?
echo "=== playback state ==="
dumpsys media_session 2>/dev/null | grep -a -E "state=PlaybackState|state=3|state=2" | head -4
echo
echo "=== T925MUSIC (all, since boot) ==="
logcat -d -s T925MUSIC:V 2>/dev/null | grep -a "T925MUSIC" | tail -12
echo
echo "=== volume writers (audio event log, tail) ==="
dumpsys audio 2>/dev/null | grep -aE "setStreamVolume|adjustSuggestedStreamVolume" | tail -6
echo
echo "=== STREAM_MUSIC ==="
dumpsys audio 2>/dev/null | sed -n '/STREAM_MUSIC/,/STREAM_ALARM/p' | head -5
