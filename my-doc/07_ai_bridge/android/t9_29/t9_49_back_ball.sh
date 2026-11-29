#!/system/bin/sh
# t9_49_back_ball.sh -- 悬浮返回球 + 无障碍返回注入的一次性授权（T9-49）
#
# 为什么需要：这台机器没有导航栏（AliSystemUI 只有一条 15px、不可聚焦的 BottomBar），
# 也没有实体返回键。前台 App 一旦把触摸全吃掉（红果TV 播放页：点/双击/长按/四向滑动
# 全无效，uiautomator 0 个节点），屏幕里没有任何入口能发出 KEYCODE_BACK。
# 于是我们自己挂一个最上层的小球：点一下 = 全局 BACK，长按 = HOME。
#
# 需要两件事，本脚本一次做完（幂等）：
#   1) SYSTEM_ALERT_WINDOW 的 appop —— 悬浮窗
#   2) 打开 BackAccessibilityService —— 借无障碍的 performGlobalAction 发按键（不需要 root）
#
# 用法：su -c 'sh /data/local/tmp/t8/t9_49_back_ball.sh'

PKG=com.tgz02.voice
SVC=$PKG/$PKG.BackAccessibilityService
LOG=/data/local/tmp/t8/back_ball.log
mkdir -p /data/local/tmp/t8
say() { echo "[$(date '+%F %T')] $*" >> "$LOG"; }

say "=== 1) SYSTEM_ALERT_WINDOW appop ==="
say "before: $(cmd appops get $PKG SYSTEM_ALERT_WINDOW 2>&1)"
cmd appops set $PKG SYSTEM_ALERT_WINDOW allow
say "after : $(cmd appops get $PKG SYSTEM_ALERT_WINDOW 2>&1)"

say "=== 2) accessibility service ==="
say "before: $(settings get secure enabled_accessibility_services) / $(settings get secure accessibility_enabled)"
# 保留系统里已经开着的其它服务，只把我们自己追加/替换
CUR=$(settings get secure enabled_accessibility_services)
case "$CUR" in
    null|"") NEW="$SVC" ;;
    *"$SVC"*) NEW="$CUR" ;;
    *) NEW="$CUR:$SVC" ;;
esac
settings put secure enabled_accessibility_services "$NEW"
settings put secure accessibility_enabled 1
say "after : $(settings get secure enabled_accessibility_services) / $(settings get secure accessibility_enabled)"

say "=== 3) 拉起小球 ==="
am startservice -n $PKG/.FloatingBackService 2>&1 | tail -1 | tee -a "$LOG"
sleep 1
say "ball log: $(tail -2 /data/data/$PKG/files/bootstrap.log 2>/dev/null | tr '\n' ' ')"
echo "done (log: $LOG)"
