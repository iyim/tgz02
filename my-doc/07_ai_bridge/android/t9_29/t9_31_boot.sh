#!/system/bin/sh
set -e
cp -f /data/local/tmp/25_nlu.sh /data/adb/service.d/25_nlu_takeover.sh
chmod 755 /data/adb/service.d/25_nlu_takeover.sh

CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf
grep -vE '^skill_music_enabled=' "$CONF" > /data/local/tmp/c931.m || true
echo 'skill_music_enabled=1' >> /data/local/tmp/c931.m
mv -f /data/local/tmp/c931.m "$CONF"
chmod 600 "$CONF"

echo "=== service.d ==="
ls -l /data/adb/service.d/
echo "=== conf ==="
grep -E '^(skill_music_enabled|skill_ownership_enabled|skill_registry_enabled)=' "$CONF"
