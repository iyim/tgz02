#!/system/bin/sh
# T9-41: what backend does the app talk to, and what did the last search see?
echo "=== app prefs (music conf) ==="
for f in /data/data/com.tgz02.voice/shared_prefs/*.xml; do
    echo "--- $f"
    grep -aoE '<(string|int|boolean) name="[^"]+"[^>]*>[^<]*' "$f" 2>/dev/null | head -8
done
echo
echo "=== last play command sent to the player ==="
grep -a "skill music: play q=" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -3
echo
echo "=== resolve lines ==="
logcat -d -s T925MUSIC:V 2>/dev/null | grep -aE "resolve|track switch" | tail -8
