#!/system/bin/sh
# 25_nlu_takeover.sh -- T9-31/T9-32: 开机自动安装并开启 NLU 接管。
#
# 背景：接管补丁只存在于 :core 进程内存里，进程一重启就没了；之前每次重启后靠人工补，
# 结果语音被原厂接管（我们的 TTS 守卫又把原厂回答丢掉）→ 用户听到"没反应"。
#
# T9-32 修正：不再自己解析 ps（开机早期 /system/bin/ps 行为与交互式不同，实测会取不到 pid），
# 直接用 injector 的 --name 让它自己找进程；失败就下一轮重试，永不放弃。
LOG=/data/local/tmp/t8/nlu_boot.log
INJ=/system/tgz02/bin/tg_injector
SO=/system/tgz02/lib/libtg_hook.so
NAME=com.alibaba.ailabs.genie.smartapp:core
mkdir -p /data/local/tmp/t8
say() { echo "[$(date '+%F %T')] $*" >> "$LOG"; }

state() {
    "$INJ" --name "$NAME" --so "$SO" --nlu-status 2>/dev/null \
      | sed -n 's/.*nlu hook_installed=\([01]\) takeover=\([01]\).*/installed=\1 takeover=\2/p' | head -1
}

say "=== nlu takeover boot script start (pid $$) ==="
first=1
while : ; do
    ST=$(state)
    case "$ST" in
        *takeover=1*)
            [ $first -eq 1 ] && say "already enabled (${ST})"
            ;;
        *)
            say "installing via --name (state=${ST:-no-process})"
            "$INJ" --name "$NAME" --so "$SO" --nlu-install 2>&1 | tail -1 >> "$LOG"
            "$INJ" --name "$NAME" --so "$SO" --nlu-on       2>&1 | tail -1 >> "$LOG"
            say "after: $(state)"
            ;;
    esac
    first=0
    sleep 20
done
