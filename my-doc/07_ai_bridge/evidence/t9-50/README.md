# T9-50 按歌单搜索：代码核查 + 真机验证

## 结论

**能，而且"搜索 → 取歌单里的歌"这两段已经在设备上跑通了（不依赖 PC 后端）。**
缺的只是"语音说出歌单意图"这一段：`MusicService` 里没有把语音接到 `searchPlaylists`。

## 链路（代码位置）

| 段 | 实现 | 位置 |
| --- | --- | --- |
| 搜歌单 | `Music.Api.searchPlaylists(ctx, kw)` | `Music.java:404-431` |
| ├ local（设备直连酷狗） | `KgClient.searchPlaylists(kw, page)` → `complexsearch.kugou.com/v1/search/special`（36 条/页，字段 `gid/specialname/img/song_count/nickname/contain`） | `KgClient.java:435` |
| └ lan（PC 后端） | `GET /api/search/playlists?kw=` | `Music.java:412` |
| UI 入口 | 我的歌单页顶部「搜「<当前歌名>」收录的歌单 ›」→ `openPlaylistSearch()` → `renderSearchedPlaylists()` | `MusicActivity.java:732-786` |
| 取歌单歌曲 | `Music.Api.tracks(gcid, 500)` → `KgClient.tracks()` → `/pubsongs/v2/get_other_list_file_nofilt?global_collection_id=<gid>` | `KgClient.java`（tracks） |

注意 `contain` 字段：酷狗在歌单条目上直接告诉你"这个歌单里命中了哪首歌"，
所以搜"黄昏"时列表会显示 `· 含「黄昏」`，这就是筛"真的收录了这首歌"的依据。

## 真机验证（2026-11-29 22:2x，设备 192.168.1.9，music.conf 无 backend= → local 直连）

1. 音乐页 →「我的歌单」：顶部出现「搜「黄昏」收录的歌单 ›」
   → `00_my_playlists_entry.png`
2. 点它 → 标题变成「同名歌单」，「黄昏」· **36 个歌单**，逐条显示 歌单名 / 歌数 / 作者 / 含「黄昏」
   - 等一分钟 求佛 黄昏 过火 一万个理由 包容 · 336 首 · 过期胶片
   - 抖音歌曲最火的歌2026【持续更新】· 592 首 · 枫 · 含「黄昏」
   - 8090后经典老歌｜时间抹不去的共同回忆 · 528 首 · 不要叫大叔 · 含「黄昏」
   - 经典老歌：承载着80后的青春回忆 · 32 首 · 世态炎凉 · 含「黄昏」
   - 华语经典老歌：给你一张过去的CD精选集 · 163 首 · 邓颖 · 含「黄昏」
   → `01_playlist_search_by_song.png`
3. 点「经典老歌：承载着80后的青春回忆」→ **播放全部（28 首）**，列出
   请不要一时兴起 / 我们还能不能再相爱 / 浪子情歌 / 我的深情给错了人 …
   （条目写 32 首、实际取到 28 首，差额 4 首应是被过滤/无版权）
   → `02_searched_playlist_tracks.png`

## 缺的两处（决定"语音能不能按歌单搜"）

1. `MusicService.playPlaylist(name)` 只调 `Music.Api.playlists()`（= 我的歌单）做名字模糊匹配，
   **完全没有调用 `searchPlaylists`**（`MusicService.java:443-495`）。
   所以语音说"播放黄昏的歌单"→ 匹配不到 → 回「没有叫「黄昏的歌单」」。
2. worker 侧只发 `playlist "我喜欢"`（`ai_worker.c:2102`，且只在没有 query 时兜底），
   没有任何"歌单搜索"的命令词/意图映射（`t9_music_am` 只有 play / playlist / next / prev / pause / resume）。

要接上，需要（未实施，等确认）：
- `MusicService` 增 `cmd=playlist`（带 `src=search`）或新增 `cmd=playlistsearch`：
  `searchPlaylists(kw)` → 用 `contain` + 分数选歌单 → `tracks(gcid)` → 整单入队；
- `ai_worker` 增意图：放/来点「含〈歌名〉的歌单」、「XX的歌单」（走 searchPlaylists）与「我的歌单」区分；
- 候选选择要和 T9-49/队列策略对齐：歌单是**整单连播**的正当场景，与"单曲点播只放一首"相反。

## PC 后端状态

`http://192.168.1.5:8848/api/session` → `code=000`（TCP 8848 拒绝连接，主机能 ping 通）。
即 python 服务当前没监听；设备现在走 local 直连，不受影响。
若切 `backend=lan`，需要后端把 `/api/search/playlists` 起起来才能用同一套 UI。
