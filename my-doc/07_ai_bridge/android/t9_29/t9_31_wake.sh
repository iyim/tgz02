#!/system/bin/sh
echo "=== runtime.xml (localASR flag) ==="
for f in /data/data/com.alibaba.ailabs.genie.smartapp/files/runtime.xml \
         /data/user/0/com.alibaba.ailabs.genie.smartapp/files/runtime.xml; do
  if [ -f "$f" ]; then echo "--- $f"; grep -o "devicesettingInfo[^>]*" "$f" | head -3; fi
done
echo
echo "=== backup from T9-20 ==="
ls -l /data/local/tmp/t9_20_bak/ 2>/dev/null
echo
echo "=== wakeup engine state ==="
logcat -d 2>/dev/null | grep -aE "UnconvWakeupManager" | tail -3
echo
echo "=== AudioIn wake lock ==="
dumpsys power 2>/dev/null | grep -a "AudioIn" | head -3
