# T9-57 “APP 重启后播放没恢复”：落盘标志错了 + 服务没被拉起

版本 1.13.35（versionCode 50）。

## 现场（12-03 07:28:43，整机被 lmkd 回收后重启）

```
07:28:43.736 T925MUSIC: restored queue: 28 tracks, index=0 playing=0 pos=1070
07:28:43.737 T925MUSIC: service created vol=20 ...
```

恢复出来了，但 `playing=0` —— 所以没有续播。08:02 那次更彻底：logcat 里**一条 T925MUSIC 都没有**，
说明 MusicService 根本没起来，只有 Activity（桌面）被 AMS 重启了。

## 四个真原因

1. `persistQueue()` 落的是瞬时的 `playing`。切歌时 `playing` 会先置 false（等 onPrepared 才 start），
   所以文件里经常是 `playing=false pos≈0`。
2. `saveTick` 只在“这一拍正在播”时重排自己；一旦某一拍在暂停（原厂抢焦点时很常见），它就永久停摆。
3. `resumeInternal()` 恢复播放后没有落盘，文件停留在暂停态。
4. 整机回收后 AMS 只重启 Activity，MusicService 没被拉起 → 连 restore 都不会发生。

## 改法

- 新增 `wantPlaying`（“用户要它响”的意图）：切歌 / 开始播 / 恢复置 true；
  用户暂停、用户停止、三连失败放弃才置 false；
- `persistQueue()` 落 `wantPlaying`；`saveTick` 每 15s 无条件重排；
- `resumeInternal()` 与 stop 命令各落一次盘；
- `Tgz02App.onCreate()`：落盘状态说“在播”且服务没活着 → `startForegroundService` 拉起来续播；
- `bootstrap.log` 增加 `music=resume requested on app start` / `music=auto-resume`。

## 实测

| 用例 | 结果 |
| --- | --- |
| 播放中 `kill -9` | `restored ... playing=1` → `auto-resume after kill` → `playing: 黄昏`（1.2 s 内接上） |
| 20 s 后看进度 | `pos=44096`（saveTick 存活，最多回退 15 s） |
| 桌面进程先起来 | `music=resume requested on app start` → `music=auto-resume index=0` |
| 用户先暂停再 `kill -9` | 落盘 `playing=false` → 恢复后 `playing=0`，**没有**续播 |

详见 `02_resume_verified.txt` / `03_paused_no_resume.txt`。

## 边界

- 被杀前最多丢 15 秒进度（`SAVE_EVERY_MS`）。
- 若链路本身取不到音源，续播会失败并按既有逻辑报“这几首都放不了”，不会无限重试。