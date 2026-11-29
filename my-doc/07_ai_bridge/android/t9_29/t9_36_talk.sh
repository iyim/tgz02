#!/system/bin/sh
# T9-36: the factory's own talk log records what it heard (this is the only place with text).
D=/data/local/tmp/t5_bridge/ai_worker
echo "=== factory_talk.log around 10:10 ==="
grep -aE "10:10:0|10:10:1" $D/factory_talk.log | tail -30
echo
echo "=== status: last native ==="
grep -aE "last_native|route_last" $D/ai_worker_status.json | head -6
