#!/system/bin/sh
# T9-31：一次场景的取证（Hook 决策 / 回执 / Worker 链路 / 音乐状态）
while [ $# -gt 0 ]; do
  case "$1" in
    --logcat) CAT="$2"; shift 2 ;;
    --log) LOG="$2"; shift 2 ;;
    *) shift ;;
  esac
done

echo "=== ack (hook -> worker) ==="
cat /data/misc/tgz02/ownership.ack.json 2>/dev/null || echo "(absent)"
echo
echo "=== hook decisions (logcat tgl) ==="
logcat -d -s tgl:V 2>/dev/null | grep -a "ownership note" | ${CAT:-tail -20}
echo
echo "=== worker ownership chain ==="
grep -a "ownership chain\|ownership GATE\|route=skill\|route=native" \
     /data/local/tmp/t5_bridge/ai_worker/ai_worker.log 2>/dev/null | ${LOG:-tail -20}
echo
echo "=== music playback state ==="
dumpsys media_session 2>/dev/null | grep -a -A4 "com.tgz02.voice" | head -14
echo
echo "=== last tts queue items ==="
ls -t /data/local/tmp/t5_bridge/tts/done 2>/dev/null | head -5
