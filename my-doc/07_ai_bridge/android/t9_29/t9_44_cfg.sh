#!/system/bin/sh
# T9-44: where does the app point for music, and what token does it use (root-only read)?
echo "=== files/music.conf ==="
cat /data/data/com.tgz02.voice/files/music.conf 2>/dev/null || echo "(absent)"
echo
echo "=== prefs ==="
grep -aoE 'name="(base|token|quality)"[^>]*>[^<]*' /data/data/com.tgz02.voice/shared_prefs/music.xml 2>/dev/null
