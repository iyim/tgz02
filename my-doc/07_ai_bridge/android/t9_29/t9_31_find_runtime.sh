#!/system/bin/sh
echo "=== find runtime.xml ==="
find /data/data/com.alibaba.ailabs.genie.smartapp -name "runtime.xml" 2>/dev/null
find /data/misc -name "runtime.xml" 2>/dev/null | head -3
echo
echo "=== current localASR value (if found) ==="
for f in $(find /data/data/com.alibaba.ailabs.genie.smartapp -name "runtime.xml" 2>/dev/null); do
  echo "--- $f"
  grep -o "localASR[^,}]*" "$f" | head -3
  grep -o "localASREnergyThreshold[^,}]*" "$f" | head -3
done
echo
echo "=== backup head ==="
head -c 300 /data/local/tmp/t9_20_bak/runtime.xml.orig 2>/dev/null
