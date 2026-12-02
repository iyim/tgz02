# T9-55 把桌面的内存优先级钉在"可见档"（ai_worker，root 侧）

## 回答"占内存不大为啥还被杀"

Android 的低内存回收**不看进程占多少内存才决定杀谁**，只看两个数：

1. `oom_score_adj`（adj，越小越重要）—— lmkd 从 adj 最大的一档开始扫，
   这一档不够就把下一档也吃掉；
2. 同一档里再看 `oom_score`（≈内存量），分高的先死。

所以"我们只占 35MB"只在**同档内**有点用；跨档时 adj 200 一定先于 adj 100 被杀。

本机实测（杀之前）：

| 进程 | adj | score |
| --- | --- | --- |
| com.tgz02.voice | 200 | ≈250 |
| com.tgz02.voice:backend | 200 | 231 |
| systemui | 100 | 164 |
| genie（主） | 100 | 178 |
| genie:core | 100 | 197 |

我们不但档位更低（200），分数还最高，所以 22:04 那两次 LMK 先点我们。
根因再加两条：屏幕一关 Activity 就不在前台（只剩前台服务的 200 档）；
而且我们同时占两个进程（主进程 + `:backend`），两个都在 200 档。

另外这台机器 `minfree` 与 `adj` 全是 `0,0,0,0,0,0`（内核 LMK 驱动关闭），
真正杀人的是用户态 `/system/bin/lmkd`；`ro.config.low_ram=true`，
厂商语音栈长期占约 195MB，所以 critical 会周期性出现。

## 做法

`ai_worker`（本来就以 root 跑、2 秒一次心跳）里加了一个 5 秒节流的小循环：

```c
/* 扫 /proc/*/cmdline，命中 com.tgz02.voice 与 com.tgz02.voice:backend，
 * 若 oom_score_adj > 100 就写回 100（可见档） */
aiw_oom_pin_tick(wu_now_ms());
```

- 选 100 而不是 0：0 会压过 systemui，代价是系统 UI 先挂；100 与 systemui/genie 同档，
  档内再按分数比，厂商那 195MB 的栈会先被收。
- 5 秒重钉一次，因为 AMS 会在进程状态变化时重写 `oom_score_adj`。
- 只在 root 下生效；写失败会打一行日志，不影响任何既有功能。

## 真机验证（2026-12-02 22:40，重启后）

```
人为写 ui=300      -> t0 adj=300  -> t6 adj=100
人为写 backend=500 -> t0 adj=500  -> t6 adj=100

worker 日志：
[aiw] 2026-12-02T22:40:27 oom pin: ui pid=1146 adj 300 -> 100
[aiw] 2026-12-02T22:40:43 oom pin: backend pid=1196 adj 500 -> 100
```

钉完同一时刻：我们 100/145、backend 100/126、systemui 100/147、genie:core 0/74
（语音引擎在前台时是 0，正常）。

音乐侧无回归：`playing: 黄昏 dur=349273ms`，播放中 adj 保持 100。

## 代价与边界

- 我们被杀的顺序从"第一个"变成"和 systemui 同一档、分数略低一点"，
  内存真的见底时仍可能被收（有 T9-54 的自动续播兜底）。
- 如果 `ai_worker` 自己挂了，钉子就不再重钉（已写入的 adj 会保留到 AMS 下次改写）。
- 没有动 lmkd 的阈值 —— 那是全机行为，风险比这个大得多。
