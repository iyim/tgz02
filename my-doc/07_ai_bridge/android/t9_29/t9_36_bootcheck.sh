#!/system/bin/sh
# T9-36: post-boot state check (takeover, conf switches, worker log tail).
echo "=== worker conf switches ==="
grep -aE '^(echo_filter|skill_registry_enabled|skill_registry_shadow|skill_ownership_enabled|ownership_dir|ui_events_)=' /data/local/tmp/t5_bridge/ai_worker/worker.conf
echo
echo "=== nlu takeover (last 3) ==="
grep -a 'NLU takeover' /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -3
echo
echo "=== worker process ==="
for p in $(ps -A -o PID,ARGS | grep 'ai_worker --work-dir' | grep -v grep | sed 's/^ *//' | cut -d' ' -f1); do
  echo "pid $p up=$(cat /proc/$p/stat | awk '{print $22}') exe=$(readlink /proc/$p/exe)"
done
echo
echo "=== ownership dir ==="
ls -l /data/misc/tgz02 2>/dev/null
echo
echo "=== volume hint file (should be absent / stale, nothing reads it) ==="
ls -l /data/local/tmp/t9_ui/voice_volume.public.json 2>/dev/null || echo "(absent)"
echo
echo "=== STREAM_MUSIC now ==="
dumpsys audio | sed -n '/STREAM_MUSIC/,/STREAM_ALARM/p' | head -6
