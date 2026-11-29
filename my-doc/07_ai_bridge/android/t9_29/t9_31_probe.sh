#!/system/bin/sh
echo "=== rc files mentioning ai_worker ==="
grep -rl ai_worker /system/etc/init/ 2>/dev/null
echo "=== service block ==="
for f in /system/etc/init/*.rc; do
  if grep -q ai_worker "$f" 2>/dev/null; then
    echo "--- $f"
    grep -n -B2 -A8 ai_worker "$f" | head -40
  fi
done
echo "=== music log tag probe (our app) ==="
logcat -d -s T925MUSIC:V 2>/dev/null | tail -5
