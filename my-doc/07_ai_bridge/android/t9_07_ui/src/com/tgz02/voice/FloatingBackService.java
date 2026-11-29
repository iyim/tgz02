/*
 * FloatingBackService.java -- T9-49: 悬浮返回球。
 *
 * 为什么要有它：这台机器是纯触摸屏，没有导航栏、没有实体返回键。一旦前台 App 自己把
 * 触摸全吃掉（红果TV 播放页实测：点中心/左上角/双击/长按/四向滑动全部无反应，
 * uiautomator 0 个节点），用户就卡在播放页里出不来 —— 只有 KEYCODE_BACK 能退，
 * 而屏幕上没有任何地方能产生这个按键。
 *
 * 这个球常驻最上层（TYPE_APPLICATION_OVERLAY），点一下 = 发一次全局 BACK，
 * 长按 = 回桌面（HOME），可以拖动到任意位置，位置存 SharedPreferences。
 *
 * 发键的两条路：
 *   1) BackAccessibilityService.performGlobalAction —— 首选，无需 root；
 *   2) 无障碍没连上时回落到 `su -c input keyevent 4`（本机是 Magisk root，ai_worker 长期是 root）。
 *
 * 开关：由 Tgz02App 在 UI 进程启动时拉起；需要 SYSTEM_ALERT_WINDOW 的 appop：
 *   cmd appops set com.tgz02.voice SYSTEM_ALERT_WINDOW allow
 */
package com.tgz02.voice;

import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.IBinder;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.TextView;

public class FloatingBackService extends Service {

    static final String TAG = "T9BackBall";

    private static final String PREFS = "back_ball";
    private static final String K_X = "x";
    private static final String K_Y = "y";

    private static final int SIZE_DP = 40;
    private static final int LONG_PRESS_MS = 550;

    private WindowManager wm;
    private View ball;
    private WindowManager.LayoutParams lp;
    private int sizePx;

    private float downRawX, downRawY;
    private int startX, startY;
    private long downAt;
    private boolean moved;

    static boolean canDraw(Context ctx)
    {
        if (Build.VERSION.SDK_INT < 23) return true;
        try {
            return Settings.canDrawOverlays(ctx);
        } catch (Throwable t) {
            return false;
        }
    }

    @Override
    public IBinder onBind(Intent intent)
    {
        return null;
    }

    @Override
    public void onCreate()
    {
        super.onCreate();
        try {
            wm = (WindowManager) getSystemService(Context.WINDOW_SERVICE);
            sizePx = Math.round(SIZE_DP * getResources().getDisplayMetrics().density);
            if (sizePx < 24) sizePx = 24;

            TextView v = new TextView(this);
            v.setText("‹");                                  // 单字形返回箭头，和系统返回键一致
            v.setTextColor(Color.WHITE);
            v.setTextSize(22f);
            v.setGravity(Gravity.CENTER);
            GradientDrawable bg = new GradientDrawable();
            bg.setShape(GradientDrawable.OVAL);
            bg.setColor(Color.parseColor("#B3000000"));       // 70% 黑
            bg.setStroke(2, Color.parseColor("#59FFFFFF"));
            v.setBackground(bg);
            v.setAlpha(0.55f);                               // 空闲时半透明，不挡戏
            ball = v;

            int type = Build.VERSION.SDK_INT >= 26
                    ? WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY
                    : WindowManager.LayoutParams.TYPE_SYSTEM_ALERT;

            lp = new WindowManager.LayoutParams(
                    sizePx, sizePx,
                    type,
                    WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                            | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS
                            | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
                    PixelFormat.TRANSLUCENT);
            lp.gravity = Gravity.TOP | Gravity.LEFT;

            SharedPreferences sp = getSharedPreferences(PREFS, Context.MODE_PRIVATE);
            int dw = getResources().getDisplayMetrics().widthPixels;
            int dh = getResources().getDisplayMetrics().heightPixels;
            lp.x = sp.getInt(K_X, dw - sizePx - 6);
            lp.y = sp.getInt(K_Y, dh / 2 - sizePx / 2);
            clamp();

            ball.setOnTouchListener(new View.OnTouchListener() {
                @Override
                public boolean onTouch(View v, MotionEvent e)
                {
                    return onBallTouch(e);
                }
            });

            wm.addView(ball, lp);
            Log.i(TAG, "ball shown at " + lp.x + "," + lp.y + " size=" + sizePx);
            Tgz02App.appendDiag(this, "backball=shown x=" + lp.x + " y=" + lp.y);
        } catch (Throwable t) {
            Log.w(TAG, "show failed: " + t);
            Tgz02App.appendDiag(this, "backball=show failed " + t);
        }
    }

    private boolean onBallTouch(MotionEvent e)
    {
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                downRawX = e.getRawX();
                downRawY = e.getRawY();
                startX = lp.x;
                startY = lp.y;
                downAt = SystemClock.uptimeMillis();
                moved = false;
                ball.setAlpha(1f);
                return true;
            case MotionEvent.ACTION_MOVE: {
                int dx = Math.round(e.getRawX() - downRawX);
                int dy = Math.round(e.getRawY() - downRawY);
                if (Math.abs(dx) > 8 || Math.abs(dy) > 8) moved = true;
                lp.x = startX + dx;
                lp.y = startY + dy;
                clamp();
                try { wm.updateViewLayout(ball, lp); } catch (Throwable ignored) { }
                return true;
            }
            case MotionEvent.ACTION_UP: {
                long held = SystemClock.uptimeMillis() - downAt;
                ball.setAlpha(0.55f);
                if (moved) {
                    getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
                            .putInt(K_X, lp.x).putInt(K_Y, lp.y).apply();
                    return true;
                }
                if (held >= LONG_PRESS_MS) doHome();
                else doBack();
                return true;
            }
            case MotionEvent.ACTION_CANCEL:
                ball.setAlpha(0.55f);
                return true;
            default:
                return false;
        }
    }

    /** 不许拖出屏幕：留 1/3 在屏内，随时能抓回来 */
    private void clamp()
    {
        int dw = getResources().getDisplayMetrics().widthPixels;
        int dh = getResources().getDisplayMetrics().heightPixels;
        int minX = -sizePx / 3;
        int maxX = dw - sizePx * 2 / 3;
        int minY = 0;
        int maxY = dh - sizePx;
        if (lp.x < minX) lp.x = minX;
        if (lp.x > maxX) lp.x = maxX;
        if (lp.y < minY) lp.y = minY;
        if (lp.y > maxY) lp.y = maxY;
    }

    private void doBack()
    {
        boolean ok = BackAccessibilityService.sendBack();
        String how = "a11y";
        if (!ok) {
            how = "root";
            ok = rootKey(4);
        }
        Log.i(TAG, "back ok=" + ok + " via=" + how);
        Tgz02App.appendDiag(this, "backball=back ok=" + ok + " via=" + how);
        if (!ok) Toast2.show(this, "返回没发出去：无障碍没连上，root 也不可用");
    }

    private void doHome()
    {
        boolean ok = BackAccessibilityService.sendHome();
        if (!ok) ok = rootKey(3);
        Log.i(TAG, "home ok=" + ok);
        Tgz02App.appendDiag(this, "backball=home ok=" + ok);
    }

    /** 兜底：直接让 root 侧注入按键（本机 Magisk，su 可用） */
    static boolean rootKey(int keycode)
    {
        String[] sus = {"/system/xbin/su", "/system/bin/su", "/sbin/su", "/su/bin/su", "su"};
        for (String su : sus) {
            Process p = null;
            try {
                p = Runtime.getRuntime().exec(new String[]{su, "-c", "input keyevent " + keycode});
                int rc = p.waitFor();
                if (rc == 0) return true;
            } catch (Throwable ignored) {
                // 下一个候选
            } finally {
                if (p != null) try { p.destroy(); } catch (Throwable ignored) { }
            }
        }
        return false;
    }

    @Override
    public void onDestroy()
    {
        try {
            if (wm != null && ball != null) wm.removeView(ball);
        } catch (Throwable ignored) { }
        Tgz02App.appendDiag(this, "backball=removed");
        super.onDestroy();
    }
}
