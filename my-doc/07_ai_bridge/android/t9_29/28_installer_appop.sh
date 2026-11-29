#!/system/bin/sh
# 28_installer_appop.sh -- 给"从本机安装 APK"的第三方安装器补 REQUEST_INSTALL_PACKAGES（T9-47）
#
# 为什么需要：本机是 YunOS TV 版设置（com.yunos.tv.settings.*），
# com.android.settings 里根本没有 android.settings.MANAGE_UNKNOWN_APP_SOURCES
# 对应的 Activity。按 Android 8.0+ 规范写的安装器（MT 管理器 bin.mt.plus 等）
# 会先 canRequestPackageInstalls() 检查，为 false 就 startActivity 跳"安装未知应用"
# 授权页 -> ActivityNotFoundException 直接崩在 startActivity 上，压根走不到安装界面。
#
# 处理办法：跳过 UI 授权，直接把 appop 置 allow，安装器检查返回 true，
# 就会直接拉起 com.android.packageinstaller/.PackageInstallerActivity。
#
# 用法：su -c 'sh /data/local/tmp/t8/28_installer_appop.sh [pkg ...]'
#   不带参数默认处理 bin.mt.plus。幂等，重复执行无副作用。

LOG=/data/local/tmp/t8/installer_appop.log
mkdir -p /data/local/tmp/t8
say() { echo "[$(date '+%F %T')] $*" >> "$LOG"; }

PKGS="$*"
[ -z "$PKGS" ] && PKGS="bin.mt.plus"

say "=== grant REQUEST_INSTALL_PACKAGES ==="
for p in $PKGS; do
    say "$p before: $(cmd appops get "$p" REQUEST_INSTALL_PACKAGES 2>&1)"
    cmd appops set "$p" REQUEST_INSTALL_PACKAGES allow >> "$LOG" 2>&1
    say "$p after : $(cmd appops get "$p" REQUEST_INSTALL_PACKAGES 2>&1)"
done
say "=== done ==="
echo "installer appop done: $PKGS (log: $LOG)"
