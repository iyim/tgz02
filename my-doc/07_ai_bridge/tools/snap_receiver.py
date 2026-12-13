#!/usr/bin/env python3
# snap_receiver.py -- T9-59 相机定时拍照的电脑端接收器
#
# 用法（在电脑上）：
#   python snap_receiver.py                 # 监听 0.0.0.0:8849，存到 ./snaps
#   python snap_receiver.py --dir D:\photos --port 8849
#   python snap_receiver.py --token 58344693635084a9c3b4cc1b
#
# 设备端配置（/data/data/com.tgz02.voice/files/cam.conf）：
#   upload_url=http://192.168.1.5:8849/snap
#   token=<和 --token 一致，留空则都不校验>
#
# 协议：POST /snap?name=YYYYMMDD-HHMMSS.jpg，body 就是 JPEG 原始字节。
# 返回 200 表示收下；设备端收到 2xx 才会删除本地文件。

import argparse
import os
import re
import sys
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs, unquote

ARGS = None


class Handler(BaseHTTPRequestHandler):
    server_version = "tg-snap/1.0"

    def _reject(self, code, msg):
        body = msg.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        u = urlparse(self.path)
        if u.path.rstrip("/") != "/snap":
            return self._reject(404, "use POST /snap?name=xxx.jpg")

        if ARGS.token:
            if self.headers.get("X-Tg-Token", "") != ARGS.token:
                return self._reject(401, "bad token")

        q = parse_qs(u.query)
        name = unquote(q.get("name", [""])[0]) or "snap-%s.jpg" % datetime.now().strftime("%Y%m%d-%H%M%S")

        # 防目录穿越 + 只收 jpg
        name = os.path.basename(name)
        if not name.lower().endswith((".jpg", ".jpeg")):
            return self._reject(400, "only jpg")

        n = int(self.headers.get("Content-Length", "0") or 0)
        if n <= 0:
            return self._reject(400, "empty body")

        # T9-62: 按天分子目录（默认 <dir>/YYYY-MM-DD/，--flat 可关掉）
        outdir = ARGS.dir
        if not ARGS.flat:
            day = datetime.now().strftime("%Y-%m-%d")
            m = re.match(r"(\d{4})(\d{2})(\d{2})-", name)
            if m:
                day = "%s-%s-%s" % (m.group(1), m.group(2), m.group(3))
            outdir = os.path.join(ARGS.dir, day)
        os.makedirs(outdir, exist_ok=True)
        path = os.path.join(outdir, name)
        tmp = path + ".part"
        left = n
        with open(tmp, "wb") as f:
            while left > 0:
                chunk = self.rfile.read(min(65536, left))
                if not chunk:
                    break
                f.write(chunk)
                left -= len(chunk)
        if left != 0:
            os.remove(tmp)
            return self._reject(400, "short body")
        os.replace(tmp, path)

        # 日志输出：pythonw 下 sys.stdout 可能是 None，写失败不能影响响应
        try:
            if ARGS.verbose:
                print("[%s] %s  %d bytes" % (datetime.now().strftime("%H:%M:%S"), name, n))
            else:
                sys.stdout.write(".")
                sys.stdout.flush()
        except Exception:
            pass

        body = b"ok"
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path.rstrip("/") in ("/", "/health"):
            body = b"tg-snap receiver alive"
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self._reject(404, "not found")

    def log_message(self, fmt, *a):
        try:
            if ARGS.verbose:
                sys.stderr.write("%s - %s\n" % (self.address_string(), fmt % a))
        except Exception:
            pass


def main():
    global ARGS
    p = argparse.ArgumentParser()
    p.add_argument("--dir", default="snaps", help="保存目录（默认 ./snaps）")
    p.add_argument("--port", type=int, default=8849)
    p.add_argument("--host", default="0.0.0.0")
    p.add_argument("--token", default="", help="和设备 cam.conf 里的 token 一致；留空不校验")
    p.add_argument("--flat", action="store_true", help="不按天分子目录，全部平铺在 --dir 下")
    p.add_argument("--verbose", action="store_true")
    ARGS = p.parse_args()

    os.makedirs(ARGS.dir, exist_ok=True)
    srv = ThreadingHTTPServer((ARGS.host, ARGS.port), Handler)
    print("listening on %s:%d -> %s" % (ARGS.host, ARGS.port, os.path.abspath(ARGS.dir)))
    if ARGS.token:
        print("token required (X-Tg-Token)")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\nbye")


if __name__ == "__main__":
    main()
