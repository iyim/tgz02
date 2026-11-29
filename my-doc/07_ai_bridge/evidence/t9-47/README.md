# T9-47 安装 APK 报错：ActivityNotFoundException (MANAGE_UNKNOWN_APP_SOURCES)

## 现象

设备上用 MT 管理器点 APK 安装，弹出「错误详情」页：

```
android.content.ActivityNotFoundException: No Activity found to handle
Intent { act=android.settings.MANAGE_UNKNOWN_APP_SOURCES dat=package:bin.mt.plus }
  at android.app.Instrumentation.checkStartActivityResult(Instrumentation.java:1937)
  at android.app.Instrumentation.execStartActivity(Instrumentation.java:1616)
  at android.app.Activity.startActivityForResult(Activity.java:4501)
  ...
  at bin.mt.plus.Main.startActivity(G6BJ:1284)
  at android.os.Handler.dispatchMessage(Handler.java:99)
```

截图：[01_mt_crash_activitynotfound.png](01_mt_crash_activitynotfound.png)

## 结论：不是我们的 App 崩，是 MT 管理器崩，根因是本 ROM 缺页面

1. MT 管理器按 Android 8.0+ 规范做事：动手装之前先
   `getPackageManager().canRequestPackageInstalls()`，为 `false` 就
   `startActivity(new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, package:自己))`
   去让用户开「安装未知应用」。
2. 本机设置是 **YunOS TV 版**（`com.android.settings` 里跑的是
   `com.yunos.tv.settings.*`），Activity 列表里**没有**任何
   `MANAGE_UNKNOWN_APP_SOURCES` / ExternalSources 页面 →
   `checkStartActivityResult` 抛 `ActivityNotFoundException`，
   MT 没有 catch，直接崩在 `Main.startActivity`。
3. 崩的地方是"跳授权页"，安装器本身是好的：
   `com.android.packageinstaller` 正常注册了
   `android.intent.action.VIEW + application/vnd.android.package-archive`
   （`file`/`content` scheme 都有）。

取证：见 [04_rom_missing_unknown_sources_page.txt](04_rom_missing_unknown_sources_page.txt)

## 修复

跳过 UI 授权，直接把 appop 打开（appops 落在 `/data/system/appops.xml`，重启保留）：

```sh
su -c 'sh /data/local/tmp/t8/28_installer_appop.sh bin.mt.plus'
# 等价于
su -c 'cmd appops set bin.mt.plus REQUEST_INSTALL_PACKAGES allow'
```

脚本：[28_installer_appop.sh](../../android/t9_29/28_installer_appop.sh)（幂等，可带多个包名）

修复后 `canRequestPackageInstalls()` 返回 true，MT 不再跳设置页，直接拉起
`com.android.packageinstaller/.PackageInstallerActivity`。

## 真机验证

| 步骤 | 结果 |
| --- | --- |
| 修复前点 APK | 「错误详情」ActivityNotFoundException 崩溃 |
| `cmd appops get bin.mt.plus REQUEST_INSTALL_PACKAGES` | `allow` |
| MT 里点 `/sdcard/Download/tg_voice_probe.apk` | 正常弹 APK 信息卡（布丁助手 1.13.23 / 38 / com.tgz02.voice）[02_mt_apk_dialog.png](02_mt_apk_dialog.png) |
| 点「安装」 | `mResumedActivity = com.android.packageinstaller/.PackageInstallerActivity`，显示「是否要为这一内置应用安装更新？」[03_install_prompt.png](03_install_prompt.png) |
| 取消安装后 | 当前 App 未受影响：`com.tgz02.voice` 1.13.23(38) 仍在跑，`ai_worker` 在跑 |

## 备注

- 这个坑跟具体 APK 没关系：任何"按规范先要未知来源授权"的安装器
  （MT 管理器、部分文件管理器、apk 安装器类工具）在本机都会这样崩。
- 我们自己的部署链路走 `adb install -r`，不经过这条路径，所以一直没暴露。
- 如果哪天系统设置被替换成带 AOSP 8.1 设置的版本，这个 appop 也照样是
  `allow`，行为不变，不需要回滚。
