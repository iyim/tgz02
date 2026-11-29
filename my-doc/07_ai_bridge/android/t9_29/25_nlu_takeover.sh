#!/system/bin/sh
# 25_nlu_takeover.sh -- T9-31: 开机自动安装并开启 NLU 接管（此前是人工步骤）。
#
# 背景：接管补丁只存在于 :core 进程内存里，进程一重启就没了。之前每次重启后没人补这一步，
# 结果语音被原厂接管（我们的 TTS 守卫又把原厂回答丢掉）→ 用户听到"没反应"。
#
# 做法：等 :core 起来 → --nlu-install → --nlu-on；之后每 20 s 看一次状态，
# 发现 takeover 掉了（:core 重启）就重新装。只读写 /data/local/tmp，不碰系统分区。
PATH=/system/bin:/system/xbin:/sbin:/vendor/bin:$PATH
export PATH
LOG=/data/local/tmp/t8/nlu_boot.log
INJ=/system/tgz02/bin/tg_injector
SO=/system/tgz02/lib/libtg_hook.so
mkdir -p /data/local/tmp/t8
say() { echo "[$(date '+%F %T')] $*" >> "$LOG"; }

core_pid() {
    /system/bin/ps -A -o PID,ARGS 2>/dev/null \
      | grep "com.alibaba.ailabs.genie.smartapp:core" \
      | grep -v tg_supervisor | grep -v grep \
      | sed -n 's/^ *\([0-9]*\).*/\1/p' | head -1
}

takeover_state() {
    # 输出 "installed=<0|1> takeover=<0|1>"
    "$INJ" --pid "$1" --so "$SO" --nlu-status 2>/dev/null \
      | sed -n 's/.*nlu hook_installed=\([01]\) takeover=\([01]\).*/installed=\1 takeover=\2/p' | head -1
}

say "=== nlu takeover boot script start (pid $$) ==="
i=0
while [ $i -lt 90 ]; do
    P=$(core_pid)
    [ -n "$P" ] && break
    sleep 2; i=$((i+1))
done
if [ -z "$P" ]; then
    say "core process not found after 180s, giving up"
    exit 1
fi
say "core pid=$P"

while : ; do
    P=$(core_pid)
    if [ -z "$P" ]; then
        say "core gone; waiting"
        sleep 5
        continue
    fi
    ST=$(takeover_state "$P")
    case "$ST" in
        *takeover=1*)
            : ;;                                  # 正常，什么都不做
        *)
            say "installing on pid=$P (state=${ST:-unknown})"
            "$INJ" --pid "$P" --so "$SO" --nlu-install 2>&1 | tail -1 >> "$LOG"
            "$INJ" --pid "$P" --so "$SO" --nlu-on       2>&1 | tail -1 >> "$LOG"
            say "after: $(takeover_state "$P")"
            ;;
    esac
    sleep 20
done
