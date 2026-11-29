#!/system/bin/sh
# T9-31：打开 ownership（表 + 哨兵），保留注册表；供六个场景使用
CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf
mkdir -p /data/misc/tgz02
chown system:system /data/misc/tgz02
chmod 0770 /data/misc/tgz02
echo 1 > /data/misc/tgz02/enable
chown root:system /data/misc/tgz02/enable
chmod 0644 /data/misc/tgz02/enable

grep -vE '^(echo_filter|skill_ownership_enabled|skill_music_enabled)=' "$CONF" > /data/local/tmp/c931.on || true
{
  echo 'echo_filter=1'
  echo 'skill_ownership_enabled=1'
  echo 'skill_music_enabled=1'
} >> /data/local/tmp/c931.on
mv -f /data/local/tmp/c931.on "$CONF"
chmod 600 "$CONF"
echo "=== conf ==="
grep -E '^(echo_filter|skill_registry_enabled|skill_registry_shadow|skill_ownership_enabled|skill_music_enabled)=' "$CONF"
ls -l /data/misc/tgz02
