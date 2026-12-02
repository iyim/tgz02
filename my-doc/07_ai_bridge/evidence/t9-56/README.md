# T9-56 07:28 那次不是"只杀我们"：整机内存崩了，加 root 侧内存守卫

## 事实（12-03 07:28:42，uptime 8.8 小时，没有重启过）

```
07:28:38.988 ActivityManager: Force stopping com.alibaba.ailabs.genie.albums
07:28:42.663 lowmemorykiller: Event upgraded to critical. memory pressure:48.
07:28:42.759 lowmemorykiller: Event upgraded to critical. memory pressure:47.
07:28:42.899 Process com.google.android.inputmethod.pinyin (5371) has died: prcp IMPB
07:28:43.242 Process com.tgz02.voice (4804) has died: prcp FGS
07:28:43.323 Process com.tgz02.voice:backend (4819) has died: prcp FGS
07:28:43.331 Process com.android.systemui (5489) has died: vis IMPF      <- 系统 UI 也死
07:28:43.335 Process com.alibaba.ailabs.genie.smartapp:business (4893) has died: vis IMPF
07:28:43.341 Process com.android.settings:SettingsProvider (5123) has died: prcp BFGS
07:28:43.349 Process com.alibaba.ailabs.genie.smartapp:core (4918) has died: fore BFGS  <- 前台也死
07:28:43.355 Process com.alibaba.ailabs.genie.smartapp (4857) has died: vis FGS
```

一次收掉 8 个进程，包含 systemui 和前台（`fore`）的 genie:core。
**所以这次不是 lmkd 单挑我们**：整机进入 critical，它一路吃到底，adj=0/100 也拦不住。
（T9-55 的钉子在这次之前是生效的，只是 critical 阶段没有"档位"可言。）

时间线还显示：07:13:16 整机进程被重启过一轮（我们的 MusicActivity 先起，
随后 genie 三件套 + settings + waft + IME + systemui 陆续起来），
15 分钟后（07:28:42）触发 critical。这段里没有哪个进程是"突然吃几百 MB"的异常大户，
红果TV 也没在跑——就是这台 985MB 机器的正常栈 + 我们 + 音乐，峰值一过线就崩。

## 关键数字：MemFree 常年只有 160~170MB，而 page cache 有 350~360MB

```
mem: free=171220k avail=518616k cached=357584k
```

lmkd 盯的是 **MemFree**（不是 MemAvailable）。只要某个瞬间有几百 MB 的分配峰值，
MemFree 就被压到阈值以下 → critical → 连坐。而缓存里其实躺着 350MB 可以随时吐出来的页。

## 做法：ai_worker 加"内存守卫 + 水位日志"

- 每 30 秒读 `/proc/meminfo`；**MemFree < 120MB** 就 `echo 3 > /proc/sys/vm/drop_caches`；
- 每 5 分钟写一行 `mem: free=… avail=… cached=…`，下次出事能直接看曲线；
- 阈值可用 `/data/local/tmp/t8/mem_guard_kb` 临时覆盖（测试用，默认 120000）。

## 实测

```
mem:      free=171220k avail=518616k cached=357584k
mem guard: MemFree below 500000k -> drop_caches, now free=371316k avail=540984k cached=191096k
```

**一次放掉 200MB 常驻缓存（171MB → 371MB）**，这就是 lmkd 不来敲门所需要的余量。
连续第二次触发也正常（缓存涨回 197MB 又被放掉）。
oom pin 仍然生效：backend adj=100（桌面在前台时 AMS 自己给 0）。

## 边界

- 如果峰值来自**匿名内存**（各 App 的堆），drop_caches 帮不上忙——那部分只能靠别人退场。
- 如果厂商语音栈自己涨到 300MB+，最有效的办法是重启它（`pkill genie:core` 之类），
  这次没做，因为会打断语音。
- 守卫只在 root 下生效；失败只打一行日志。
