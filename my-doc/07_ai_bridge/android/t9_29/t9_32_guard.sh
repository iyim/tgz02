#!/system/bin/sh
SO=/system/tgz02/lib/libtg_ttsguard_t8156.so
echo "=== deployed guard build info ==="
ls -l "$SO"
for s in "auto trigger skipped" "hold active" "stop/exit hold" "continuity: hold value"; do
  printf '%-24s : ' "$s"
  strings "$SO" | grep -c "$s"
done
echo
echo "=== local build (source, for comparison) ==="
ls -l /data/adb/modules/t9_19e_guard/system/tgz02/lib/libtg_ttsguard_t8156.so 2>/dev/null || echo "(module copy absent)"
