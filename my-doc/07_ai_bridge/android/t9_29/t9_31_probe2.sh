#!/system/bin/sh
echo "=== ai_worker service block ==="
grep -n -B2 -A10 "service tg_worker\|ai_worker" /system/etc/init/tg_stack.rc | head -50
echo
echo "=== music-related log tags in our app ==="
logcat -d 2>/dev/null | grep -aE "T925|MusicService|tgz02.*music" | tail -8
