#!/system/bin/sh
echo "=== bin/lib ==="
ls -l /system/tgz02/bin/ /system/tgz02/lib/ 2>/dev/null
echo "=== supervisor strings ==="
strings /system/tgz02/bin/tg_supervisor 2>/dev/null | grep -E "TG_NLU|TG_OWN|tg_inject|env" | head -20
echo "=== injector strings ==="
strings /system/tgz02/bin/tg_injector 2>/dev/null | grep -E "TG_NLU|TG_OWN|hook|env" | head -20
echo "=== who starts supervisor ==="
grep -rn "tg_supervisor" /data/adb/service.d /data/adb/post-fs-data.d /data/adb/modules/*/service.sh 2>/dev/null | head -10
