#!/system/bin/sh
# 26_screen_sleep.sh -- 自动息屏（T9-45）
#
# 背景（真机实测）：
#   出厂设置 stay_on_while_plugged_in=7（插电就永不熄屏），所以"自动关屏"永远不生效；
#   屏幕超时本身是 60000 ms。把 stay_on 清零，框架就会按时息屏（实测：15 s 超时 -> Dreaming -> Asleep）。
#
# 本脚本在开机时把这两项写回（厂商 UI 有可能会在启动时改回去，所以放在 service.d 里兜底）：
#   - stay_on_while_plugged_in = 0      插电也允许息屏
#   - screen_off_timeout       = 超时毫秒（默认 60000；改这个值就是"多久没操作自动关屏"）
#
# 立即关屏（语音"关闭屏幕"）走的是原厂 screen_off 链路，已实测有效，不需要这个脚本。

LOG=/data/local/tmp/t8/screen_sleep.log
MS=${SCREEN_OFF_MS:-60000}
mkdir -p /data/local/tmp/t8

say() { echo "[$(date '+%F %T')] $*" >> "$LOG"; }

say "=== screen sleep setup (timeout=${MS}ms) ==="
say "before: stay_on=$(settings get global stay_on_while_plugged_in 2>/dev/null) timeout=$(settings get system screen_off_timeout 2>/dev/null)"

settings put global stay_on_while_plugged_in 0
# 超时值现在由 App 的「设置 → 自动关屏」负责（写的是同一个 system 设置，重启后保留）。
# 只有显式 FORCE_TIMEOUT=1 时开机才覆盖它。
if [ "${FORCE_TIMEOUT:-0}" = "1" ]; then
    settings put system screen_off_timeout "$MS"
fi

# 屏保（AerialDream）在超时后接管屏幕，看着像"没关"：默认关掉，让超时后直接休眠。
# 想保留屏保就把 SCREENSAVER=1 传进来（或把下面一行删掉）。
settings put secure screensaver_enabled "${SCREENSAVER:-0}"

say "after : stay_on=$(settings get global stay_on_while_plugged_in 2>/dev/null) timeout=$(settings get system screen_off_timeout 2>/dev/null) screensaver=$(settings get secure screensaver_enabled 2>/dev/null)"
