#!/system/bin/sh
# T9-36: after the change -- prove the app never writes the volume any more.
echo "=== every setStreamVolume in this boot, by writer ==="
dumpsys audio 2>/dev/null | grep -aE "setStreamVolume" | sed 's/.*setStreamVolume/  setStreamVolume/' | tail -20
echo
echo "=== writes by com.tgz02.voice (must be 0 since the service start) ==="
dumpsys audio 2>/dev/null | grep -aE "setStreamVolume.*com.tgz02.voice" | wc -l
echo
echo "=== T925MUSIC log (whole boot) ==="
logcat -d -s T925MUSIC:V 2>/dev/null | grep -a "T925MUSIC" | tail -20
echo
echo "=== player state ==="
dumpsys audio 2>/dev/null | grep -a "piid:" | tail -2
