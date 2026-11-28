#!/system/bin/sh
# T9-30：把新构建装进 Magisk 模块（开机 overlay 生效），并准备归属表目录。
# 注意：不要往 /data/local/tmp 留可执行副本（T9-26 的教训）。
set -e
MOD=/data/adb/modules/t9_25_music
SRC=/data/local/tmp/t9_30_upload
DIR=/data/misc/tgz02

echo "=== before ==="
md5sum $MOD/system/tgz02/bin/ai_worker $MOD/system/tgz02/lib/libtg_hook.so 2>/dev/null || true

cp -f $SRC/ai_worker $MOD/system/tgz02/bin/ai_worker
cp -f $SRC/libtg_hook.so $MOD/system/tgz02/lib/libtg_hook.so
chmod 755 $MOD/system/tgz02/bin/ai_worker
chmod 644 $MOD/system/tgz02/lib/libtg_hook.so

echo "=== after ==="
md5sum $MOD/system/tgz02/bin/ai_worker $MOD/system/tgz02/lib/libtg_hook.so

echo "=== ownership dir ==="
mkdir -p "$DIR"
chown system:system "$DIR"
chmod 0770 "$DIR"
echo 1 > "$DIR/enable"
chown root:system "$DIR/enable"
chmod 0644 "$DIR/enable"
ls -ld "$DIR"
ls -l "$DIR"

echo "=== module files ==="
ls -l $MOD/system/tgz02/bin/ $MOD/system/tgz02/lib/
