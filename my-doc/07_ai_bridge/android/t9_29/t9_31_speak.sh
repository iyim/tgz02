#!/system/bin/sh
# T9-31：用原厂 TTS 把指令念出来、让麦克风（无 AEC）听见，从而驱动真实 ASR->Hook->Worker 链路。
# 用法：sh t9_31_speak.sh "<要说的话>" [等待秒数]
# 说明：
#   - echo_filter 已关闭（否则 Worker 会把这段自播当成回声丢掉）；
#   - inbox 只接受 --inbox-allowed-uid（10071）的文件，所以必须 chown 成 App 的 uid，
#     否则会被当成外来请求丢弃（这是 T9-06 就有的安全设计，不是 bug）。
TEXT="$1"
WAIT="${2:-14}"
INBOX=/data/local/tmp/t9_ui/inbox
EV="say-$(date +%s)-$$"

mkdir -p "$INBOX"
printf '{"v":1,"kind":"say","event_id":"%s","text":"%s"}\n' "$EV" "$TEXT" > "$INBOX/$EV.json.tmp"
chown 10071:10071 "$INBOX/$EV.json.tmp" 2>/dev/null || true
chmod 600 "$INBOX/$EV.json.tmp"
mv "$INBOX/$EV.json.tmp" "$INBOX/$EV.json"
echo "spoke-request: event=$EV text=$TEXT"
sleep "$WAIT"
echo "=== inbox result for $EV ==="
cat "/data/local/tmp/t9_ui/result/$EV.json" 2>/dev/null || echo "(no receipt)"
cat "/data/local/tmp/t9_ui/rejected/$EV.json" 2>/dev/null || echo "(not rejected)"
