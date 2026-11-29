#!/system/bin/sh
echo "=== our music service log ==="
logcat -d 2>/dev/null | grep -a "T925MUSIC" | tail -8
echo
echo "=== media session (our app) ==="
dumpsys media_session 2>/dev/null | grep -a -A4 "com.tgz02.voice" | head -10
echo
echo "=== audio playback state ==="
dumpsys audio 2>/dev/null | grep -a -E "AudioPlaybackConfiguration|player piid" | tail -6
