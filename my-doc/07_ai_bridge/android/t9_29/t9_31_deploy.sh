#!/system/bin/sh
set -e
M=/data/adb/modules/t9_25_music/system/tgz02
CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf

cp -f /data/local/tmp/t931_aiw  $M/bin/ai_worker
cp -f /data/local/tmp/t931_hook.so $M/lib/libtg_hook.so
chmod 755 $M/bin/ai_worker
chmod 644 $M/lib/libtg_hook.so
echo "=== module ==="
md5sum $M/bin/ai_worker $M/lib/libtg_hook.so

# echo_filter 必须关掉：我们要用原厂 TTS 把指令念出来，否则 Worker 会把它当回声丢掉
grep -vE '^echo_filter=' "$CONF" > /data/local/tmp/c931.new || true
echo 'echo_filter=0' >> /data/local/tmp/c931.new
mv -f /data/local/tmp/c931.new "$CONF"
chmod 600 "$CONF"
echo "=== conf keys ==="
grep -E '^(echo_filter|skill_registry_enabled|skill_registry_shadow|skill_ownership_enabled|ownership_dir)=' "$CONF"
