#!/system/bin/sh
# T9-31 安全路径验证（真机、真实 TTS 输出）：事件没有 Hook 决策 -> 不执行本地技能，且必须说出来
EV="t9-31-synth-$(date +%s)"
W=/data/local/tmp/t5_bridge/work/events.jsonl
echo "=== append synthetic asr_final event=$EV ==="
printf '{"version":1,"rec":"asr_final","event_id":"%s","event_type":"asr_final","pid":4242,"session_id":"s-synth","text":"播放周杰伦的晴天","text_bytes":24,"text_chars":8,"is_final":true,"received_at_ms":1,"recv_at_ms":2,"stored_at_ms":3,"seq":9001}\n' "$EV" >> "$W"
sleep 9
echo
echo "=== worker: chain / gate / refusal ==="
grep -a "ownership GATE\|ownership chain\|ownership refusal\|route=" /data/local/tmp/t5_bridge/ai_worker/ai_worker.log | tail -8
echo
echo "=== did we speak something? (queue done newer than 1 min) ==="
find /data/local/tmp/t5_bridge/tts/done -name "*.ok" -mmin -1 2>/dev/null | tail -5
echo
echo "=== ack decisions (should NOT contain $EV) ==="
grep -o "\"e\":\"[^\"]*\"" /data/misc/tgz02/ownership.ack.json 2>/dev/null | tail -5
echo "(expected: no line for $EV)"
