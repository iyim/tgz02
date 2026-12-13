/*
 * CameraSnapService.java -- T9-59: 定时后台拍照（不弹相机界面、不出预览）
 *
 * 设备事实（2026-12-13 实测）：1 个前置摄像头，Camera1 shim，支持 320x240 ~ 1600x1200，
 * 默认 picture-size 1280x960；当前无客户端占用，厂商 com.alibaba.ailabs.ar.monitor 只在
 * 开机/人脸相关时短暂连一下。所以后台抓帧大部分时间能独占相机。
 *
 * 关键点：Camera2 只挂一个 ImageReader(JPEG) 作为输出，不建预览 Surface ——
 * 没有预览就没有取景画面，也不会拉起相机 App。
 *
 * 用法（服务不 exported，用 root 发）：
 *   am startservice -n com.tgz02.voice/.CameraSnapService \
 *       --ei interval 30 --ei limit 0 --ei width 640 --ei height 480
 *   am startservice -n com.tgz02.voice/.CameraSnapService --es cmd stop
 *
 * 落地：files/snaps/YYYYMMDD-HHMMSS.jpg，最多留 KEEP 张（超出删最旧）。
 * 需要 CAMERA 权限：pm grant com.tgz02.voice android.permission.CAMERA
 */
package com.tgz02.voice;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.media.Image;
import android.media.ImageReader;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.PowerManager;
import android.os.SystemClock;
import android.util.Log;
import android.view.Surface;

import java.io.File;
import java.io.FileOutputStream;
import java.nio.ByteBuffer;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.Locale;

public class CameraSnapService extends Service {

    static final String TAG = "T9CAM";
    private static final String CHANNEL = "tg-cam";
    private static final int NOTIF_ID = 0x7A13;

    private static final int DEFAULT_INTERVAL = 30;
    private static final int DEFAULT_W = 640;
    private static final int DEFAULT_H = 480;
    /** 本地最多留多少张（/data 只剩 600MB 左右，必须靠上传+删除兜住） */
    private static final int KEEP = 100;
    private static final int MAX_RETRY = 3;

    private Handler main;
    private Handler cam;
    private HandlerThread camThread;
    private PowerManager.WakeLock wl;
    private NotificationManager nm;

    private int intervalSec = DEFAULT_INTERVAL;
    private int limit;                       /* 0 = 一直拍 */
    private int width = DEFAULT_W;
    private int height = DEFAULT_H;
    private int shots;
    private int fails;

    private boolean busy;
    private int retry;
    private String cameraId = "";
    private CameraDevice device;
    private CameraCaptureSession session;
    private ImageReader reader;

    /* ------------------------------------------------------------------ 入口 */

    @Override public void onCreate()
    {
        super.onCreate();
        main = new Handler(getMainLooper());
        camThread = new HandlerThread("cam-snap");
        camThread.start();
        cam = new Handler(camThread.getLooper());
        nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
        PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
        wl = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "tgz02:camsnap");
        wl.setReferenceCounted(false);
        buildChannel();
        INSTANCE = this;
        Log.i(TAG, "service created");
    }

    @Override public int onStartCommand(Intent it, int flags, int startId)
    {
        startForeground(NOTIF_ID, notification());
        if (it != null && "stop".equals(it.getStringExtra("cmd"))) {
            Log.i(TAG, "stop requested; shots=" + shots + " fails=" + fails);
            stopSelf();
            return START_NOT_STICKY;
        }
        /* T9-61: 没有显式 extra 时按 cam.conf 走（设置页写的就是这份配置） */
        intervalSec = Math.max(5, confInt(this, "interval", DEFAULT_INTERVAL));
        width = Math.max(160, confInt(this, "width", DEFAULT_W));
        height = Math.max(120, confInt(this, "height", DEFAULT_H));
        if (it != null) {
            if (it.hasExtra("interval")) intervalSec = Math.max(5, it.getIntExtra("interval", DEFAULT_INTERVAL));
            if (it.hasExtra("limit")) limit = Math.max(0, it.getIntExtra("limit", 0));
            if (it.hasExtra("width")) width = Math.max(160, it.getIntExtra("width", DEFAULT_W));
            if (it.hasExtra("height")) height = Math.max(120, it.getIntExtra("height", DEFAULT_H));
        }
        Log.i(TAG, "start interval=" + intervalSec + "s limit=" + limit
                + " size=" + width + "x" + height);
        main.removeCallbacks(tick);
        main.postDelayed(tick, 1500);          /* 先等一拍，别和刚起来的系统抢 */
        return START_STICKY;
    }

    @Override public IBinder onBind(Intent intent) { return null; }

    @Override public void onDestroy()
    {
        main.removeCallbacks(tick);
        closeAll();
        release();
        Log.i(TAG, "service destroyed; shots=" + shots + " fails=" + fails);
        INSTANCE = null;
        if (camThread != null) camThread.quitSafely();
        super.onDestroy();
    }

    /* ------------------------------------------------------------------ 定时 */

    private final Runnable tick = new Runnable() {
        public void run()
        {
            if (limit > 0 && shots >= limit) {
                Log.i(TAG, "limit reached (" + shots + "), stop");
                stopSelf();
                return;
            }
            sweep();          /* 上一次没传上去的，先补传 */
            shoot();
        }
    };

    private void scheduleNext()
    {
        main.removeCallbacks(tick);
        main.postDelayed(tick, Math.max(5, intervalSec) * 1000L);
    }

    /* ------------------------------------------------------------------ 一次拍照 */

    private void shoot()
    {
        if (busy) { Log.w(TAG, "skip: previous shot still running"); scheduleNext(); return; }
        busy = true;
        acquire();
        long t0 = SystemClock.elapsedRealtime();
        try {
            CameraManager mgr = (CameraManager) getSystemService(Context.CAMERA_SERVICE);
            if (mgr == null) { finish(false, "no camera manager", t0); return; }
            if (cameraId.length() == 0) cameraId = pickCamera(mgr);
            if (cameraId == null) { finish(false, "no camera device", t0); return; }
            mgr.openCamera(cameraId, openCb, cam);
        } catch (Throwable t) {
            finish(false, "open: " + t, t0);
        }
    }

    /** 优先前摄；找不到就用 0 */
    private static String pickCamera(CameraManager mgr)
    {
        try {
            String[] ids = mgr.getCameraIdList();
            if (ids == null || ids.length == 0) return null;
            for (int i = 0; i < ids.length; i++) {
                CameraCharacteristics c = mgr.getCameraCharacteristics(ids[i]);
                Integer facing = c.get(CameraCharacteristics.LENS_FACING);
                if (facing != null && facing == CameraCharacteristics.LENS_FACING_FRONT) return ids[i];
            }
            return ids[0];
        } catch (Throwable t) {
            Log.w(TAG, "pickCamera: " + t);
            return null;
        }
    }

    private final CameraDevice.StateCallback openCb = new CameraDevice.StateCallback() {
        public void onOpened(CameraDevice d)
        {
            device = d;
            try {
                reader = ImageReader.newInstance(width, height, ImageFormat.JPEG, 2);
                reader.setOnImageAvailableListener(imageCb, cam);
                List<Surface> outs = new ArrayList<Surface>();
                outs.add(reader.getSurface());
                d.createCaptureSession(outs, sessionCb, cam);
            } catch (Throwable t) {
                finish(false, "createSession: " + t, 0);
            }
        }
        public void onDisconnected(CameraDevice d)
        {
            finish(false, "disconnected", 0);
        }
        public void onError(CameraDevice d, int code)
        {
            finish(false, "device error " + code, 0);
        }
    };

    private final CameraCaptureSession.StateCallback sessionCb = new CameraCaptureSession.StateCallback() {
        public void onConfigured(CameraCaptureSession s)
        {
            session = s;
            try {
                CaptureRequest.Builder b = device.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE);
                b.addTarget(reader.getSurface());
                b.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
                b.set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON);
                s.capture(b.build(), null, cam);
            } catch (Throwable t) {
                finish(false, "capture: " + t, 0);
            }
        }
        public void onConfigureFailed(CameraCaptureSession s)
        {
            finish(false, "configure failed", 0);
        }
    };

    private final ImageReader.OnImageAvailableListener imageCb = new ImageReader.OnImageAvailableListener() {
        public void onImageAvailable(ImageReader r)
        {
            Image img = null;
            long t0 = SystemClock.elapsedRealtime();
            try {
                img = r.acquireNextImage();
                ByteBuffer buf = img.getPlanes()[0].getBuffer();
                byte[] data = new byte[buf.remaining()];
                buf.get(data);
                File dir = snapDir();
                String name = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date()) + ".jpg";
                File f = new File(dir, name);
                FileOutputStream fos = new FileOutputStream(f);
                try { fos.write(data); } finally { fos.close(); }
                prune(dir);
                Log.i(TAG, "snap ok " + name + " bytes=" + data.length
                        + " took=" + (SystemClock.elapsedRealtime() - t0) + "ms");
                finish(true, null, 0);
                uploadAsync(f);
            } catch (Throwable t) {
                finish(false, "write: " + t, 0);
            } finally {
                if (img != null) try { img.close(); } catch (Throwable ignored) { }
            }
        }
    };

    /** 收尾：关掉相机、释放锁、计数、排下一拍 */
    private void finish(boolean ok, String why, long t0)
    {
        if (ok) { shots++; retry = 0; }
        else {
            fails++;
            Log.w(TAG, "snap FAIL " + why + " (fail#" + fails + " retry=" + retry + ")");
        }
        closeAll();
        release();
        busy = false;
        if (!ok && retry < MAX_RETRY) {
            retry++;
            main.removeCallbacks(tick);
            main.postDelayed(tick, 1000);      /* 抢不到相机：1 秒后重试 */
            return;
        }
        scheduleNext();
    }

    private void closeAll()
    {
        if (session != null) { try { session.close(); } catch (Throwable ignored) { } session = null; }
        if (device != null) { try { device.close(); } catch (Throwable ignored) { } device = null; }
        if (reader != null) { try { reader.close(); } catch (Throwable ignored) { } reader = null; }
    }

    private void acquire()
    {
        try { if (wl != null && !wl.isHeld()) wl.acquire(15000); } catch (Throwable ignored) { }
    }

    private void release()
    {
        try { if (wl != null && wl.isHeld()) wl.release(); } catch (Throwable ignored) { }
    }

    /* ------------------------------------------------------------------ 自启 */

    private static volatile CameraSnapService INSTANCE;

    /** 服务是否在跑（设置页显示状态用） */
    static boolean running() { return INSTANCE != null; }

    /** T9-61：设置页改配置用——保留 cam.conf 里其它键，只改这一项 */
    static void setConf(Context c, String key, String val)
    {
        try {
            File f = new File(c.getFilesDir(), "cam.conf");
            java.util.LinkedHashMap<String, String> map = new java.util.LinkedHashMap<String, String>();
            if (f.exists()) {
                java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(f));
                try {
                    String line;
                    while ((line = r.readLine()) != null) {
                        String s = line.trim();
                        if (s.length() == 0 || s.startsWith("#")) continue;
                        int eq = s.indexOf('=');
                        if (eq <= 0) continue;
                        map.put(s.substring(0, eq).trim(), s.substring(eq + 1).trim());
                    }
                } finally { r.close(); }
            }
            map.put(key, val);
            StringBuilder sb = new StringBuilder();
            for (String k : map.keySet()) sb.append(k).append('=').append(map.get(k)).append('\n');
            java.io.FileOutputStream fos = new java.io.FileOutputStream(f, false);
            try { fos.write(sb.toString().getBytes("UTF-8")); } finally { fos.close(); }
            Log.i(TAG, "conf set " + key + "=" + val);
        } catch (Throwable t) {
            Log.w(TAG, "setConf: " + t);
        }
    }

    /** 按 cam.conf 决定起/停（设置页开关直接调它） */
    static void apply(Context c)
    {
        try {
            Intent i = new Intent(c, CameraSnapService.class);
            if (autoStart(c)) {
                if (Build.VERSION.SDK_INT >= 26) c.startForegroundService(i);
                else c.startService(i);
            } else {
                c.stopService(i);
            }
        } catch (Throwable t) {
            Log.w(TAG, "apply: " + t);
        }
    }

    /** 改了间隔：在跑就重启一次让新值生效 */
    static void restart(Context c)
    {
        try {
            c.stopService(new Intent(c, CameraSnapService.class));
            if (autoStart(c)) {
                Intent i = new Intent(c, CameraSnapService.class);
                if (Build.VERSION.SDK_INT >= 26) c.startForegroundService(i);
                else c.startService(i);
            }
        } catch (Throwable t) {
            Log.w(TAG, "restart: " + t);
        }
    }

    /** T9-60：cam.conf 里 auto_start=1 时，进程一起来就自动开拍（开机即生效） */
    static boolean autoStart(Context c)
    {
        return "1".equals(conf(c, "auto_start", "0").trim());
    }

    /** 读 cam.conf 的整数值（interval 等） */
    static int confInt(Context c, String key, int dflt)
    {
        try {
            return Integer.parseInt(conf(c, key, String.valueOf(dflt)).trim());
        } catch (Throwable t) {
            return dflt;
        }
    }

    /** 静态版 conf()：给 Application 启动时读配置用 */
    static String conf(Context c, String key, String dflt)
    {
        try {
            File f = new File(c.getFilesDir(), "cam.conf");
            if (!f.exists()) return dflt;
            java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(f));
            try {
                String line;
                while ((line = r.readLine()) != null) {
                    line = line.trim();
                    if (line.length() == 0 || line.startsWith("#")) continue;
                    int eq = line.indexOf('=');
                    if (eq <= 0) continue;
                    if (line.substring(0, eq).trim().equalsIgnoreCase(key)) {
                        return line.substring(eq + 1).trim();
                    }
                }
            } finally { r.close(); }
        } catch (Throwable ignored) { }
        return dflt;
    }

    /* ------------------------------------------------------------------ 上传 */

    private static final java.util.concurrent.ExecutorService UP =
            java.util.concurrent.Executors.newSingleThreadExecutor();

    /** 把本地还没传成功的照片补传（每次最多 5 张，避免堵住定时器） */
    private void sweep()
    {
        try {
            File[] all = snapDir().listFiles();
            if (all == null || all.length == 0) return;
            Arrays.sort(all, new java.util.Comparator<File>() {
                public int compare(File a, File b) { return Long.compare(a.lastModified(), b.lastModified()); }
            });
            int n = Math.min(5, all.length);
            for (int i = 0; i < n; i++) uploadAsync(all[i]);
        } catch (Throwable t) {
            Log.w(TAG, "sweep: " + t);
        }
    }

    /** 每拍完一张就丢给上传线程；失败就留在本地，下一次 tick 再扫一遍 */
    private void uploadAsync(final File f)
    {
        UP.execute(new Runnable() {
            public void run()
            {
                String url = conf("upload_url", "http://192.168.1.5:8849/snap");
                String token = conf("token", "");
                if (url.length() == 0) return;
                try {
                    java.net.HttpURLConnection c = (java.net.HttpURLConnection)
                            new java.net.URL(url + "?name=" + f.getName()).openConnection();
                    c.setRequestMethod("POST");
                    c.setConnectTimeout(5000);
                    c.setReadTimeout(15000);
                    c.setDoOutput(true);
                    c.setFixedLengthStreamingMode((int) f.length());
                    c.setRequestProperty("Content-Type", "image/jpeg");
                    if (token.length() > 0) c.setRequestProperty("X-Tg-Token", token);
                    java.io.FileInputStream in = new java.io.FileInputStream(f);
                    try {
                        java.io.OutputStream out = c.getOutputStream();
                        byte[] buf = new byte[8192];
                        int n;
                        while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                        out.flush();
                        out.close();
                    } finally {
                        in.close();
                    }
                    int code = c.getResponseCode();
                    c.disconnect();
                    if (code >= 200 && code < 300) {
                        if (f.delete()) Log.i(TAG, "upload ok " + f.getName() + " code=" + code);
                        else Log.w(TAG, "upload ok but delete failed: " + f.getName());
                    } else {
                        Log.w(TAG, "upload FAIL " + f.getName() + " code=" + code);
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "upload FAIL " + f.getName() + " : " + t);
                }
            }
        });
    }

    /** 读 files/cam.conf 的 key=value（热读，改完下一张就生效） */
    private String conf(String key, String dflt)
    {
        try {
            File f = new File(getFilesDir(), "cam.conf");
            if (!f.exists()) return dflt;
            java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(f));
            try {
                String line;
                while ((line = r.readLine()) != null) {
                    line = line.trim();
                    if (line.length() == 0 || line.startsWith("#")) continue;
                    int eq = line.indexOf('=');
                    if (eq <= 0) continue;
                    if (line.substring(0, eq).trim().equalsIgnoreCase(key)) {
                        return line.substring(eq + 1).trim();
                    }
                }
            } finally { r.close(); }
        } catch (Throwable ignored) { }
        return dflt;
    }

    /* ------------------------------------------------------------------ 文件 */

    private File snapDir()
    {
        File d = new File(getFilesDir(), "snaps");
        if (!d.exists()) d.mkdirs();
        return d;
    }

    /** 只留最新的 KEEP 张 */
    private void prune(File dir)
    {
        try {
            File[] all = dir.listFiles();
            if (all == null || all.length <= KEEP) return;
            Arrays.sort(all, new java.util.Comparator<File>() {
                public int compare(File a, File b) { return Long.compare(a.lastModified(), b.lastModified()); }
            });
            int drop = all.length - KEEP;
            for (int i = 0; i < drop; i++) {
                if (all[i].delete()) Log.i(TAG, "pruned " + all[i].getName());
            }
        } catch (Throwable t) {
            Log.w(TAG, "prune: " + t);
        }
    }

    /* ------------------------------------------------------------------ 通知 */

    private void buildChannel()
    {
        if (Build.VERSION.SDK_INT < 26 || nm == null) return;
        NotificationChannel ch = new NotificationChannel(CHANNEL, "定时拍照",
                NotificationManager.IMPORTANCE_LOW);
        ch.setShowBadge(false);
        nm.createNotificationChannel(ch);
    }

    private Notification notification()
    {
        Notification.Builder b;
        if (Build.VERSION.SDK_INT >= 26) b = new Notification.Builder(this, CHANNEL);
        else b = new Notification.Builder(this);
        return b.setContentTitle("定时拍照")
                .setContentText("每 " + intervalSec + " 秒一张（后台，无预览）")
                .setSmallIcon(android.R.drawable.ic_menu_camera)
                .setOngoing(true)
                .build();
    }
}
