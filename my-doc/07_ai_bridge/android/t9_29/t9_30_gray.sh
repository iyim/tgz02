#!/system/bin/sh
# T9-30：推送新 hook、开启注册表与归属表（灰度），然后由调用方决定何时重启。
set -e
MOD=/data/adb/modules/t9_25_music
SRC=/data/local/tmp/t9_30_upload
CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf

cp -f $SRC/libtg_hook.so $MOD/system/tgz02/lib/libtg_hook.so
chmod 644 $MOD/system/tgz02/lib/libtg_hook.so
md5sum $MOD/system/tgz02/bin/ai_worker $MOD/system/tgz02/lib/libtg_hook.so

# 幂等追加：先清掉同名键，再写一份
if [ -f "$CONF" ]; then
  cp -f "$CONF" "${CONF}.t930.bak"
  grep -vE '^(skill_registry_enabled|skill_registry_shadow|skill_ownership_enabled|ownership_dir)=' "$CONF" > "${CONF}.new" || true
else
  : > "${CONF}.new"
fi
cat >> "${CONF}.new" <<'EOF'
skill_registry_enabled=1
skill_registry_shadow=1
skill_ownership_enabled=1
ownership_dir=/data/misc/tgz02
EOF
mv -f "${CONF}.new" "$CONF"
chown root:root "$CONF"
chmod 600 "$CONF"
echo "=== conf tail ==="
tail -6 "$CONF"
