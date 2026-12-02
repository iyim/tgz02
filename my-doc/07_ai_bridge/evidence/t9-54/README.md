# T9-54 音乐"放着放着突然停了"：低内存被系统回收 + 恢复后自动续播

版本 1.13.30（versionCode 45）。设备 `192.168.1.9:5555`，排查时间 2026-12-02 22:04 / 22:19。

> 号段说明：`evidence/t9-53` 是另一条在写的「技能页 + 英语陪练」线（未提交，manifest 用 44/1.13.29），
> 所以这次排在 T9-54、版本 45。

## 结论：不是播放器挂了，是进程被系统的低内存杀手杀了

`logcat` 原文（22:04，两次停止 = 两次 kill）：

```
22:04:01.731 lowmemorykiller: Event upgraded to critical. memory pressure:49.
22:04:01.731 lowmemorykiller: Killing 'com.tgz02.voice' (23957), uid 10071, adj 200
22:04:01.731 lowmemorykiller:    to free 16900kB because system is under critical memory pressure
22:04:01.865 ActivityManager: Process com.tgz02.voice (pid 23957) has died: prcp FGS
22:04:01.881 ActivityManager: Scheduling restart of crashed service .../.MusicService in 1000ms

22:04:04.328 lowmemorykiller: Event upgraded to critical. memory pressure:49.
22:04:04.329 lowmemorykiller: Killing 'com.tgz02.voice:backend' (3269)   -> 10764kB
22:04:04.359 lowmemorykiller: Killing 'com.google.android.inputmethod.pinyin' (3763) -> 15236kB
22:04:04.382 lowmemorykiller: Killing 'com.tgz02.voice' (24349)          -> 35500kB
```

`MediaPlayer` 就在这个进程里，进程被 `SIGKILL` 掉，声音自然断；
服务虽然被系统按 `START_STICKY` 立刻重建（`restored queue: 23 tracks, index=5`），
但**重建后只恢复队列、不恢复播放**，所以用户看到的就是"突然暂停、要手动点播放"。

## 为什么内存会到 critical

本机 985MB，当前 PSS 排行（`dumpsys meminfo`）：

```
 97,900K  com.alibaba.ailabs.genie.smartapp:core   厂商语音引擎
 63,102K  com.alibaba.ailabs.genie.smartapp
 40,377K  system
 33,593K  com.alibaba.ailabs.genie.smartapp:business
 29,428K  com.tgz02.voice                          ← 我们
 26,491K  com.topjohnwu.magisk:root:0
 21,454K  com.topjohnwu.magisk
 19,458K  com.android.systemui
```

厂商语音栈一家 ~195MB，加上 Magisk 两个进程 ~48MB，余量本来就不多；
22:03:58 系统还在 `Force stopping genie.screensaver / genie.albums`（屏保场景切换），
紧接着内存压力冲到 critical，LMK 开始按 adj 200 连续收割前台服务——
我们只是其中最"没存在感"的那个（屏幕已关、Activity 不在前台）。

## 修复（1.13.30）

1. **恢复后自动续播**（根治用户可见现象）
   - `persistQueue()` 现在把 `playing` 和 `pos`（毫秒）一起落盘；
   - 播放期间每 15s 存一次进度（`saveTick`）；
   - `onCreate()` 里若上次 `playing=true`，直接 `playAt(index)` 并把进度塞回 `pendingSeekMs`，
     在 `onPrepared` 里 seek 到原位再 start；
   - `onDestroy()` 落一次盘（用户主动 stop → `playing=false`，下次不会被误续播）；
   - `pauseInternal()` 本来就会 `saveQueue()`，所以"用户自己暂停"同样记成 `playing=false`。
2. **降低被杀概率**：`onTrimMemory(level >= RUNNING_LOW)` 时 `CoverCache.trim()`
   把 12MB 封面缓存整体清掉（`MEM.evictAll()`）。

## 真机验证

| 用例 | 结果 |
| --- | --- |
| 播放中 `kill -9`（模拟 LMK） | 22:19:24.98 进程死 → 22:19:25.37 `restored queue ... playing=1 pos=43324` → `auto-resume after kill` → `resume seek 43324ms on 黄昏` → 22:19:26.24 `playing: 黄昏`（**1.3 秒接上，进度不丢**） |
| 用户先暂停再 `kill -9` | 落盘 `playing=false`；重建后 `restored ... playing=0 pos=52231`，**没有** auto-resume、没有起播 |
| 内存紧张回调 | `am send-trim-memory <pid> RUNNING_CRITICAL` → `onTrimMemory level=15 -> cover cache evicted` |

日志：`01_lowmemorykiller_evidence.txt`（LMK 原文）、`02_meminfo_top_consumers.txt`、
`03_auto_resume_after_kill.txt`、`04_user_paused_no_auto_resume.txt`、`05_trim_memory.txt`。

## 还剩下的风险（如实说明）

- LMK 是系统行为，我们改不了阈值；1GB 机器 + 厂商语音栈 195MB 的底子，critical 压力还会再来。
  现在最坏表现是"声音断 1~2 秒再续上"，不再是"停在那儿等你点"。
- 进度最多回退 15 秒（`SAVE_EVERY_MS`）。
- 如果被杀的瞬间系统内存仍然紧张，重建的服务可能又被杀（22:04 就是连续两次）；
  自动续播会跟着再来一次，但不会崩。
- 想进一步降风险的话，下一步可以把 `:backend` 进程（约 11MB）在播放期间停掉，
  或者把播放挪到独立进程（`android:process=":player"`）——都属结构性改动，先不动。
