# T9-60 定时拍照「开机自启」：设备侧 + 电脑侧

版本 1.13.40（versionCode 55）。

## 设备侧

`cam.conf`（`/data/data/com.tgz02.voice/files/cam.conf`）新增 `auto_start=1`：

```
auto_start=1
interval=30
width=640
height=480
upload_url=http://192.168.1.5:8849/snap
token=58344693635084a9c3b4cc1b
```

`Tgz02App.onCreate()` 读它，命中就直接 `startForegroundService(CameraSnapService)`，
参数从配置里取（interval/width/height）。因为桌面 App 是开机自启的，所以**设备一开机就自动开始每 30 秒拍一张**。

验证（kill -9 模拟进程重建）：

```
15:46:54.827 proc=com.tgz02.voice action=ui (DataService get + backend start)
15:46:54.900 cam=auto start requested
15:46:55.146 T9CAM: service created
15:46:55.151 T9CAM: start interval=30s limit=0 size=640x480
15:46:57.348 T9CAM: snap ok 20261213-154657.jpg bytes=91141 took=3ms
15:46:57.461 T9CAM: upload ok 20261213-154657.jpg code=200
```

## 电脑侧

启动项：`%APPDATA%\Microsoft\Windows\Start Menu\Programs\Startup\tg-snap-receiver.cmd`

```bat
@echo off
set PY=C:\Program Files\Python311\pythonw.exe
set SCRIPT=D:\tgz02\OS\system\my-doc\07_ai_bridge\tools\snap_receiver.py
set DEST=D:\tgz02\snaps
if not exist "%DEST%" mkdir "%DEST%"
start "" "%PY%" "%SCRIPT%" --dir "%DEST%" --port 8849 --token 58344693635084a9c3b4cc1b
```

- 用 `pythonw.exe`，登录后静默启动，不弹黑框；
- 照片落在 `D:\tgz02\snaps\`；
- 健康检查：`http://127.0.0.1:8849/health` → `tg-snap receiver alive`。

## 过程中修掉的一个坑

`pythonw` 下 `sys.stdout` / `sys.stderr` 是 `None`，原先的 `print()` / `sys.stdout.write(".")` 会抛异常，
表现为**文件已经存下来了、但设备端收到 "Empty reply from server"**，于是设备以为失败、下一轮重传。
现在 `snap_receiver.py` 里所有日志写入都包了 `try/except`，实测恢复成 `code=200`。

## 现在的状态

- 设备：每 30 秒拍一张 640×480，拍完立刻上传，上传成功即删本地；
- 电脑：登录后接收器自动起，照片进 `D:\tgz02\snaps`；
- 断电重启后两边都不需要人工干预。

## 仍需注意

- 设备重启后 `cam.conf` 里的 `auto_start=1` 才生效——重装 APK **不要覆盖** `files/cam.conf`（APK 升级不会动 files 目录，安全）；
- 重装 APK 必须带 `-g`（本 ROM 没有 `pm grant`），否则相机权限丢失；
- 电脑只登录不开机时不会接收，设备端会攒到 100 张后丢最旧的。
