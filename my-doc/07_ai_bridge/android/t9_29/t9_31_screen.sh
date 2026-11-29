#!/system/bin/sh
echo "=== screen state ==="
dumpsys power 2>/dev/null | grep -aE "mWakefulness=|Display Power" | head -3
echo "=== wake the screen ==="
input keyevent KEYCODE_WAKEUP
input keyevent KEYCODE_MENU
sleep 3
dumpsys power 2>/dev/null | grep -aE "mWakefulness=" | head -2
echo "=== wakeup engine after screen on ==="
logcat -c 2>/dev/null || true
sleep 6
logcat -d 2>/dev/null | grep -aE "UnconvWakeupManager|onWakeup|startWakeup|WakeupEngine" | tail -8
