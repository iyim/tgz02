#!/system/bin/sh
# 关闭"自动续听"的全部开关：
#   守卫侧（:core 内）：continuity_enable=0 关掉整个续听线程；continuity_auto=0 关掉 TTS 后自动开麦
#   Worker 侧：continuous_dialog_enabled=0（不再写续听请求、不再装填续听窗口）
set -e
mkdir -p /data/local/tmp/t7
CONF=/data/local/tmp/t7/renew.conf

# 保留已有配置里的其它键，只改这两个
if [ -f "$CONF" ]; then
  grep -vE '^(continuity_enable|continuity_auto)=' "$CONF" > /data/local/tmp/renew.new || true
else
  : > /data/local/tmp/renew.new
fi
{
  echo 'continuity_enable=0'
  echo 'continuity_auto=0'
} >> /data/local/tmp/renew.new
mv -f /data/local/tmp/renew.new "$CONF"
chmod 644 "$CONF"

W=/data/local/tmp/t5_bridge/ai_worker/worker.conf
grep -vE '^continuous_dialog_enabled=' "$W" > /data/local/tmp/w.new || true
echo 'continuous_dialog_enabled=0' >> /data/local/tmp/w.new
mv -f /data/local/tmp/w.new "$W"
chmod 600 "$W"

echo "=== renew.conf ==="
cat "$CONF"
echo "=== worker ==="
grep -E '^continuous' "$W"
