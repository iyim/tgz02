#!/system/bin/sh
# T9-31 场景 6：关掉音乐技能，看点歌指令会不会静默/双执行
CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf
grep -vE '^skill_music_enabled=' "$CONF" > /data/local/tmp/c931.s6 || true
echo 'skill_music_enabled=0' >> /data/local/tmp/c931.s6
mv -f /data/local/tmp/c931.s6 "$CONF"
chmod 600 "$CONF"
grep -E '^(skill_music_enabled|skill_ownership_enabled|skill_registry_enabled)=' "$CONF"
