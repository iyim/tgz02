# T9-62 照片按天分子目录

## 改动

	ools/snap_receiver.py：

`python
outdir = ARGS.dir
if not ARGS.flat:
    day = datetime.now().strftime("%Y-%m-%d")
    m = re.match(r"(\d{4})(\d{2})(\d{2})-", name)   # 优先用文件名里的日期
    if m:
        day = "%s-%s-%s" % (m.group(1), m.group(2), m.group(3))
    outdir = os.path.join(ARGS.dir, day)
`

- 日期优先取**文件名里的 YYYYMMDD**（设备时钟），取不到才用接收时刻；
- --flat 可关闭分目录；
- 启动脚本 snap_receiver_start.cmd 不用改。

## 现状

`
D:\tgz02\snaps\
  2026-12-13\        43 张（旧的 40 张也按文件名日期归档进来了）
`

最近几张：

`
20261213-160412.jpg  94560 B  16:04:13
20261213-160442.jpg  94210 B  16:04:43
20261213-160513.jpg  94741 B  16:05:14
20261213-160544.jpg  94901 B  16:05:45
20261213-160614.jpg  94825 B  16:06:15
20261213-160645.jpg  94872 B  16:06:46
`

间隔稳定 ~30 秒，设备端日志 snap ok … → upload ok code=200。

## 备注

- 跨天会自动新建 2026-12-14\，不需要人工干预；
- 想按"天+小时"再细分的话，把 day 拼成 %Y-%m-%d/%H 即可（一行改动）。