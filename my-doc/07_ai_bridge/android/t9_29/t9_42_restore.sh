#!/system/bin/sh
# T9-42: restore the switches this investigation touched.
CONF=/data/local/tmp/t5_bridge/ai_worker/worker.conf
grep -vE '^skill_music_enabled=' "$CONF" > /data/local/tmp/t942.conf
echo 'skill_music_enabled=1' >> /data/local/tmp/t942.conf
mv -f /data/local/tmp/t942.conf "$CONF"
chown root:root "$CONF"
chmod 600 "$CONF"

echo "=== switches ==="
grep -E '^skill_music_enabled' "$CONF"

for p in $(ps -A -o PID,ARGS | grep 'ai_worker --work-dir' | grep -v grep | sed 's/^ *//' | cut -d' ' -f1); do
    kill -INT "$p" 2>/dev/null
done
sleep 3
sh /system/tgz02/scripts/run_ai_worker.sh start >/dev/null 2>&1
sleep 2
echo "=== worker ==="
ps -A -o PID,ARGS | grep 'ai_worker --work-dir' | grep -v grep | head -1
