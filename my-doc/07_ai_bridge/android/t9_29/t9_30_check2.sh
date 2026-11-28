#!/system/bin/sh
echo "=== /system hook ==="
md5sum /system/tgz02/lib/libtg_hook.so
echo "=== dir ==="
ls -l /data/misc/tgz02
echo "=== table ==="
cat /data/misc/tgz02/ownership.json 2>/dev/null || echo "(table absent)"
echo
echo "=== ack ==="
cat /data/misc/tgz02/ownership.ack.json 2>/dev/null || echo "(ack absent)"
echo
echo "=== hook logcat (tgl) ==="
logcat -d 2>/dev/null | grep -a "ownership rx" | tail -5
echo "=== supervisor log ==="
tail -5 /data/local/tmp/t8/supervisor.log 2>/dev/null
