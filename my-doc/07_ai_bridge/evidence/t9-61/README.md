# T9-61 设置页里配置「定时拍照」开关与间隔

版本 1.13.41（versionCode 56）。

## 改动

设置页新增 **相机** 卡片（在「设备」下方，向下滚一屏可见）：

```
相机
┌──────────────────────────────────────────────┐
│ 定时拍照  [开/关]        拍照间隔   30 秒 ›  │
│ 每 30 秒一张             越大越省电          │
└──────────────────────────────────────────────┘
```

- **开关**：写 `cam.conf` 的 `auto_start=1/0`，并立即起/停 `CameraSnapService`；
- **间隔**：单选框 10 秒 / 30 秒 / 1 分钟 / 5 分钟 / 10 分钟 / 30 分钟，
  写 `interval` 后重启服务让新值生效，页面 `recreate()` 刷新文案。

## 实现要点

- `CameraSnapService` 新增静态接口：`setConf(ctx,key,val)`（保留其它键只改一行）、
  `apply(ctx)`（按 auto_start 起停）、`restart(ctx)`（改间隔后重启）、`running()`；
- `onStartCommand` 现在**先读 cam.conf 再被 intent extra 覆盖**，所以"设置页改完 / 开机自启 / 命令行带参"三种入口一致；
- 设置页只碰 `auto_start` 和 `interval`，`upload_url` / `token` / `width` / `height` 原样保留。

## 真机验证

| 操作 | 结果 |
| --- | --- |
| 间隔改 10 秒 | `conf set interval=10` → 服务重启 → `start interval=10s` → 照片继续上传 200 |
| 开关关 | `conf set auto_start=0` → `service destroyed` |
| 开关开 | `conf set auto_start=1` → 服务重启 → 继续拍 |
| 间隔改回 30 秒 | `interval=30` → `start interval=30s` → `snap ok …155936.jpg` |

截图：`01_settings_camera_card.png`（卡片）、`02_interval_picker.png`（选择框）、
`03_interactions.txt`（日志原文）。

## 备注

- 这台机器 600px 高，相机卡片在「设备」下面，需要向下滚一屏；如果嫌深，可以把它挪到第一屏（改 `SettingsHomeActivity.buildBody()` 里插入顺序即可）。
- 开关状态来自 `cam.conf` 的 `auto_start`，所以重启后 UI 与实际一致。
