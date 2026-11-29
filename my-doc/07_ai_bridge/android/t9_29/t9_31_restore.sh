#!/system/bin/sh
# T9-31 收尾：回到"未启用接管"的安全状态（注册表仍 Shadow），并恢复回声过滤
CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf
set -e

grep -vE '^(echo_filter|skill_ownership_enabled)=' "$CONF" > /data/local/tmp/c931.fin || true
{
  echo 'echo_filter=1'
  echo 'skill_ownership_enabled=0'
} >> /data/local/tmp/c931.fin
mv -f /data/local/tmp/c931.fin "$CONF"
chmod 600 "$CONF"

# 归属表开关：关掉（Hook 立即回到 mask 逻辑）
rm -f /data/misc/tgz02/enable
rm -f /data/misc/tgz02/ownership.ack.json
rm -f /data/misc/tgz02/ownership.json

echo "=== conf ==="
grep -E '^(echo_filter|skill_registry_enabled|skill_registry_shadow|skill_ownership_enabled|ownership_dir)=' "$CONF"
echo "=== ownership dir ==="
ls -l /data/misc/tgz02
