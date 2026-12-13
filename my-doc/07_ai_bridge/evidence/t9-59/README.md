# T9-59 定时后台拍照（不弹相机界面）+ 上传电脑

版本 1.13.39（versionCode 54）。设备 `192.168.1.9:5555`，PC `192.168.1.5`。

## 结论：已经跑通

- **每 30 秒（可配）后台拍一张，全程不出现取景画面、不跳相机 App**；
- 640×480 JPEG ≈ 90KB，单张耗时 **1~7ms**；
- **息屏也能拍**（`mWakefulness=Asleep` 期间连拍 4 张全部成功）；
- 拍完立刻 HTTP 上传到电脑，**上传成功（200）才删本地文件**；失败留在本地，下一轮补传。

## 实现

`CameraSnapService`（前台服务，`tg-cam` 通知）：

1. **Camera2 + 只挂一个 `ImageReader(JPEG)` 输出**，不创建预览 Surface —— 没有预览就没有取景画面，
   也不会拉起相机 App。优先选前摄（`LENS_FACING_FRONT`）。
2. 定时器 `Handler.postDelayed(interval)`；拍照期间持 `PARTIAL_WAKE_LOCK`（15s 超时），拍完释放。
3. **冲突重试**：`CAMERA_IN_USE` / `SecurityException` / configure 失败 → 1 秒后重试，最多 3 次，
   之后等下一轮（厂商 `ar.monitor` 抢相机时不会把链路打断）。
4. 落地 `files/snaps/YYYYMMDD-HHMMSS.jpg`，**只留最近 100 张**（/data 只剩 600MB 左右）。
5. 上传：`POST <upload_url>?name=<file>`，body 是 JPEG 原始字节，带 `X-Tg-Token`；
   2xx 才删本地。配置热读 `files/cam.conf`：

```
upload_url=http://192.168.1.5:8849/snap
token=58344693635084a9c3b4cc1b
```

## 电脑端

`tools/snap_receiver.py`（python3，仅标准库）：

```bash
python snap_receiver.py --dir D:\photos\snaps --port 8849 --token 58344693635084a9c3b4cc1b
# 健康检查: http://192.168.1.5:8849/health
```

## 真机验证（2026-12-13）

| 用例 | 结果 |
| --- | --- |
| 本地连拍 3 张（10s 间隔） | `snap ok ... bytes=95337/95119/94646`，无任何 UI |
| 息屏连拍 4 张 + 上传 | `mWakefulness=Asleep`，4 张全部 `upload ok code=200`，设备目录清空 |
| 电脑端收件 | 7 个文件，字节数与设备端完全一致（见 `04_received_on_pc.txt`） |
| 相机占用 | 采集时 `Active Camera Clients: []`；厂商 `ar.monitor` 只在开机短暂连接 |

样例照片：`05_sample_640x480.jpg`（真实拍摄，前摄 640×480）。

## 用法

```sh
# 开始（每 30 秒一张，一直拍）
su -c 'am startservice -n com.tgz02.voice/.CameraSnapService --ei interval 30 --ei limit 0'

# 拍 N 张就停 / 改分辨率
su -c 'am startservice -n com.tgz02.voice/.CameraSnapService --ei interval 30 --ei limit 100 --ei width 1280 --ei height 960'

# 停止
su -c 'am startservice -n com.tgz02.voice/.CameraSnapService --es cmd stop'
```

> 注意：本 ROM 的 `pm` / `cmd package` 都没有 `grant` 子命令，运行时权限是用
> `adb install -r -g` 授予的（`dumpsys` 里 `android.permission.CAMERA: granted=true`）。
> 以后重装 APK 记得带 `-g`，否则相机打不开（日志会报 `SecurityException`）。

## 代价与边界

- **发热/耗电**：30 秒唤醒一次相机，长期跑机身会热。建议插电用 30 秒、电池用 5 分钟
  （改 `--ei interval 300` 即可）。
- **相机独占**：厂商人脸/手势功能启动时会抢相机，那几拍会失败并自动重试，不会崩。
- **存储**：本地只留 100 张；若电脑端接收器没开，照片会攒到 100 张后开始丢最旧的。
- **上传没有鉴权之外的加密**，局域网内明文；需要的话可以再加 TLS 或换成 cifs 直写共享目录（445 端口是通的）。

## 还没做的（可选）

- 开机自启（现在是手动 `am startservice`，或让 `Tgz02App` 读 `cam.conf` 的 `auto_start=1` 自动拉起）；
- 上传失败告警（现在只有 logcat 的 `upload FAIL`）；
- 按时间段拍照（比如只在白天）。
