# T9-48 前台 App「返回不回去、点不出返回按钮」的成因与出路

## 现象

红果TV（`com.hongguotv.nativeapp`）在前台时：

- 播放页点屏幕没有任何反应，不弹控制条、不弹返回按钮；
- 详情页点左上角「‹ 返回」，第一下没反应；
- 系统里也找不到任何导航栏/返回键。

## 结论（三条，互相独立）

### 1. 这台机器没有系统导航栏

`dumpsys window` 里根本没有 `NavigationBar` 窗口，只有一条 15px 高的
`BottomBar`（`com.android.systemui`，`mFrame=[0,585][1024,600]`）：

- `fl=#80840048` 含 `FLAG_NOT_FOCUSABLE`，`canReceiveKeys()=false`
- `vsysui=0x600` = `LAYOUT_HIDE_NAVIGATION|LAYOUT_FULLSCREEN`
- 实测点它、从底边上滑都没有任何反应
- `settings get secure navigation_mode` / `policy_control` 都是 `null`

所以"点一下弹出返回按钮"这件事在这台机器上不存在——系统压根没做导航栏。

### 2. 红果TV 播放页是全屏沉浸，且触摸不切控件

窗口 `vsysui=0x1606`（`IMMERSIVE_STICKY|HIDE_NAVIGATION|FULLSCREEN|LAYOUT_*`）。
播放页 `uiautomator dump` **0 个 text 节点**，实测：

| 操作 | 结果 |
| --- | --- |
| 点中心 (512,300) | 无变化，无控制条 |
| 点左上角 (40,40) | 无变化 |
| 右滑 / 下滑 | 无变化 |
| 返回键 `keyevent 4` | 回到剧集详情 ✔ |

它是按遥控器设计的（页面文案都写着"方向键选择，确定播放"），触摸不是主要输入。

### 3. 详情页的「‹ 返回」是焦点式控件，要连点两下

```xml
<node text="‹ 返回" class="android.widget.TextView"
      clickable="true" focusable="true" bounds="[51,31][118,73]" />
```

实测：

```
open card     => ‹ 返回 | 剧集详情
tap#1 (84,52) => ‹ 返回 | 剧集详情     <- 第一下只给焦点
tap#2 (84,52) => 首页 | 随心看         <- 第二下才触发
```

## 可用的退出路径（都在真机验证过）

1. **返回键**（遥控器/键盘/`adb shell input keyevent 4`）：播放页 → 详情页 → 首页，逐级有效。
2. **详情页连点两下**左上角「‹ 返回」。
3. **HOME 键**（`input keyevent 3`）直接回桌面，桌面是我们的 `com.tgz02.voice/.VoiceHomeActivity`。

## 后续可选的补法

这台机器没有导航栏，返回能力只能由 App 自己提供。我们自己的语音 App 是最合适的落点：

- **语音「返回 / 退出」**：ai_worker 有 root，直接 `input keyevent 4`；或 App 内走 hook。
- **悬浮返回球**：需要 `SYSTEM_ALERT_WINDOW`（当前 `cmd appops get com.tgz02.voice SYSTEM_ALERT_WINDOW`
  为 `No operations`，清单也没声明），授一下 appop 即可常驻一个小球，点一下发 BACK。

## 证据文件

- `01_player_fullscreen_no_controls.png` 播放页：全屏、无任何控件
- `02_player_after_center_tap.png` 点中心后：只有视频帧变化，没有浮层
- `03_detail_page_has_back_button.png` 详情页：左上角「‹ 返回」（要连点两下）
- `04_no_system_navbar_and_app_back_behavior.txt` 窗口属性 + 逐条实测记录
