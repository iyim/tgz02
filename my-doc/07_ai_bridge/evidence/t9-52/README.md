# T9-52 控制栏不再压住歌词 / 队列 / 歌单列表

## 问题

控制栏（磨砂层 + 进度条 + 播放键）是 T9-43 为了出磨砂效果做成"浮在内容之上"的一层
（`FrameLayout` 覆盖，`Gravity.BOTTOM`，112dp）。后果是**内容区一直延伸到屏幕底**，
最后几行永远压在栏底下：

- 队列：第 7 行（"车站"）被切掉；滚到最底时第 28 行也只剩半行
- 歌词：当前行下方的歌词被栏盖住
- 我的歌单：最后一行"经典老歌大放送"贴着栏边

## 改法：把栏从"浮层"改成"垂直布局的最后一格"

`MusicActivity.build()`：

```
改前                                   改后
FrameLayout root                       FrameLayout root
├── LinearLayout col (填满)             └── LinearLayout col (填满)
│   ├── topBar 56dp                         ├── topBar 56dp
│   └── content (weight 1)                  ├── content (weight 1)   ← 高度自动让出栏
└── FrostPanel bar 112dp (Gravity.BOTTOM)   └── FrostPanel bar 112dp  ← 正常子 View
```

磨砂效果**没有丢**：`FrostPanel.capture()` 拍的是"栏上方同高度的一条"（
`translate(0, -(barTop - barHeight))`），不是栏背后的内容，所以栏变成正常子 View 之后
照样能取到上方 112dp 的封面/歌词/列表做 1/6 缩放 + RenderScript 模糊。

顺带把滚动区底部留白从 `BAR_H + 10` 收到 6dp（栏已经不吃内容，不需要再让位）。

## 真机验证（1.13.28 / versionCode 43）

| 位置 | 结果 |
| --- | --- |
| 队列滚到最底 | 第 28 行「有一种爱叫做放手 / 阿木」完整可见，与栏之间还有空隙 |
| 歌词 | 最后一行「黄昏再美终要黑夜」整行在栏上方 |
| 我的歌单 | 4 行歌单全部在栏上方，最后一行不再贴边 |
| 封面列 | 封面 / 标题 / 歌手 / 128k 全部完整（内容区 432dp 够用） |
| 磨砂 | 栏仍取上方内容做模糊，视觉上是半透明磨砂 + 顶部一条分隔线 |

截图：`01_before_bar_covers_last_row.png`（改前，第 7 行被切）·
`02_after_queue_bottom_fully_visible.png` · `03_after_lyric_above_bar.png` ·
`04_after_playlist_rows.png`

## 备注

- 内容区高度从 544dp 降到 432dp：队列一屏 6 行、歌词 7 行，仍够用；
  如果以后想要更多行，可以把 `BAR_H_DP` 从 112 降到 100 或把顶栏 56dp 收窄。
- 栏里的圆角（16dp）现在与同一底色叠在一起，视觉上只剩顶部这条 0.5dp 分隔线；
  这是预期效果——栏和页面同色时不该有硬边。
