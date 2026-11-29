#!/system/bin/sh
# T9-36: install the new worker into the Magisk module overlay and restart it through the
# image launcher (the /system path is a ro mount; the module dir is the live source).
set -e
MOD=/data/adb/modules/t9_25_music/system/tgz02
NEW=/data/local/tmp/t936_aiw

echo "=== before ==="
md5sum $MOD/bin/ai_worker /system/tgz02/bin/ai_worker

cp -f $NEW $MOD/bin/ai_worker
chmod 755 $MOD/bin/ai_worker

echo "=== after (module and image view) ==="
md5sum $MOD/bin/ai_worker /system/tgz02/bin/ai_worker
