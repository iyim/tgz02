#!/system/bin/sh
# 列出所有会设置 hook 环境变量/注入 hook 的启动脚本（只读）
echo "=== dirs ==="
ls -l /data/adb/service.d 2>/dev/null
ls -l /data/adb/post-fs-data.d 2>/dev/null
echo "=== grep TG_NLU / libtg_hook / tg_injector ==="
for f in /data/adb/service.d/* /data/adb/post-fs-data.d/* /data/adb/modules/*/service.sh /data/adb/modules/*/post-fs-data.sh; do
  [ -f "$f" ] || continue
  if grep -qE "TG_NLU|libtg_hook|tg_injector|tgz02" "$f" 2>/dev/null; then
    echo "--- $f"
    grep -nE "TG_NLU|libtg_hook|tg_injector|tgz02" "$f" | head -12
  fi
done
echo "=== modules ==="
ls /data/adb/modules
