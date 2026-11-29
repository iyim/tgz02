#!/system/bin/sh
echo "=== renew.conf (guard config) ==="
if [ -f /data/local/tmp/t7/renew.conf ]; then
  cat /data/local/tmp/t7/renew.conf
else
  echo "(absent)"
fi
echo
echo "=== worker continuity keys ==="
grep -E "^continuous" /data/local/tmp/t5_bridge/ai_worker/worker.conf || echo "(none)"
