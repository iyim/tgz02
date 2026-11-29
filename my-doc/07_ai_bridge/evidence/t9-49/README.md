# T9-49 悬浮返回球：给没有导航栏的机器补一个触摸可用的返回入口

## 问题（用户："我说的是播放的时候无法返回"）

红果TV（`com.hongguotv.nativeapp`）播放页是全屏沉浸 + 触摸完全不响应：

| 操作 | 结果 |
| --- | --- |
| 点中心 / 左上角 / 右上角 / 底部 | 无反应，不弹控制条 |
| 双击 / 长按 1.5s | 无反应 |
| 四向滑动 | 无反应 |
| `uiautomator dump` | **0 个可访问节点** |
| `keyevent 4`（返回键） | 能退 —— 但机器上没有返回键 |

而这台机器**没有系统导航栏**：`dumpsys window` 里只有一条 15px 高、
`FLAG_NOT_FOCUSABLE`、`canReceiveKeys()=false` 的 `BottomBar`，点它和从底边上滑都不出东西。
结果是：用户在播放页里既退不出来，也看不到任何"返回"。

## 做法

给自家的桌面 App 加两样东西，让屏幕上有地方能发出 `KEYCODE_BACK`：

1. `FloatingBackService` —— 最上层小圆球（`TYPE_APPLICATION_OVERLAY`，40dp，空闲 55% 透明度）
   - **点一下 = 全局 BACK**
   - **长按 0.55s = HOME**
   - 可拖动，位置存 `SharedPreferences`，拖不出屏幕
2. `BackAccessibilityService` —— 不订阅任何事件，只借
   `AccessibilityService.performGlobalAction(GLOBAL_ACTION_BACK/HOME)` 发按键
   （不需要 root，也不需要平台签名；运行时 `setServiceInfo`，工程没有 `res/` 树）

发键两条路：先走无障碍，没连上再回落到 `su -c input keyevent 4`（本机 Magisk root）。

授权是幂等脚本：[t9_49_back_ball.sh](../../android/t9_29/t9_49_back_ball.sh)
（`cmd appops set com.tgz02.voice SYSTEM_ALERT_WINDOW allow` + 打开无障碍服务 + 拉起服务）

## 真机验证（1.13.24，versionCode 39）

```
18:40:23.416 backball=start requested
18:40:23.464 backball=shown x=978 y=280        <- 球出现在右边缘中部
18:40:23.469 a11y=connected                    <- 无障碍连上
18:40:45.353 backball=back ok=true via=a11y
18:41:55.462 backball=back ok=true via=a11y
18:42:08.626 backball=home ok=true
```

播放页端到端（干净状态，无控制条）：

```
player:        0 nodes
after ball tap: 21 nodes :: 首页 | 随心看 | 找剧     <- 点一下球就退出播放页
```

长按球 → `mResumedActivity = com.tgz02.voice/.VoiceHomeActivity`（回桌面成功）。

## 截图

- `01_ball_on_home.png` 桌面上右边缘的小球
- `02_ball_over_player.png` 小球压在全屏视频上（播放页）
- `03_ball_tap_exits_player.png` 点一下球：播放页退出到红果TV 首页
- `04_after_second_tap_home.png` 长按球回桌面的状态
- `05_device_log.txt` 授权 + bootstrap.log + uiautomator 计数原始记录

## 备注

- 播放页第一次 BACK 在"控制条已显示"的状态下只是收起控制条（App 自身行为），再点一次才退出；
  干净播放状态下点一次就退出。
- 无障碍服务在这台机器上偶发 `a11y=unbound` → 下一秒又 `connected`，不影响点击（有 root 兜底）。
- 球常驻；如果以后要开关，可在「设置」里加一行开关，改 `FloatingBackService` 的启停即可。
