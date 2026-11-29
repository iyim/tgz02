#!/system/bin/sh
echo "=== app version / install time ==="
dumpsys package com.tgz02.voice 2>/dev/null | grep -E "versionName|versionCode|lastUpdateTime" | head -4
echo
echo "=== app processes ==="
ps -A -o PID,ARGS 2>/dev/null | grep com.tgz02.voice | grep -v grep | head -3
echo
echo "=== is music playing? ==="
logcat -d 2>/dev/null | grep -a "T925MUSIC" | tail -4
echo
echo "=== media session ==="
dumpsys media_session 2>/dev/null | grep -a -A3 "com.tgz02.voice" | head -6
echo
echo "=== STREAM_MUSIC now ==="
dumpsys audio 2>/dev/null | grep -A4 STREAM_MUSIC | grep -a Current
