#!/system/bin/sh
# 27_write_settings.sh -- 给「设置 → 自动关屏」授予 WRITE_SETTINGS（T9-46）
#
# 为什么需要：改 SCREEN_OFF_TIMEOUT 要走 Settings.System，这是"特殊权限"，
# 只在清单里声明不够；本机 App 装在 /data（system 标记），系统不会自动授予，
# 所以开机时用 appops 兜一次（幂等，重复执行无副作用）。

LOG=/data/local/tmp/t8/write_settings.log
mkdir -p /data/local/tmp/t8
say() { echo "[$(date '+%F %T')] $*" >> "$LOG"; }

say "=== grant WRITE_SETTINGS ==="
say "before: $(cmd appops get com.tgz02.voice WRITE_SETTINGS 2>/dev/null)"
cmd appops set com.tgz02.voice WRITE_SETTINGS allow
say "after : $(cmd appops get com.tgz02.voice WRITE_SETTINGS 2>/dev/null)"
