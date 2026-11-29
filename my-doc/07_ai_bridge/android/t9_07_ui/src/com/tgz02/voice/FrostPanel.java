/*
 * FrostPanel.java -- T9-43: 底部控制栏的"磨砂半透明"背景
 *
 * 为什么要自己写：这台机器是 Android 8.1（API 27），没有 RenderEffect/BlurMaskFilter 的实时
 * 背景模糊；系统也没有 Window#setBackgroundBlurRadius（那是 Android 12+）。
 *
 * 做法（代价很小，视觉接近毛玻璃）：
 *   1. 取"栏上方同高度的一条"屏幕内容（不取栏自己，避免自己糊自己），缩到 1/6；
 *   2. RenderScript ScriptIntrinsicBlur（半径 12）出一张很小的模糊图；
 *   3. onDraw 里把这张小图拉伸铺满整个栏，再压一层半透明白（alpha 150）+ 顶部一条极淡的分隔线；
 *   4. RenderScript 不可用时自动退化为"半透明白"（仍然比原来的实色底更接近磨砂）。
 *
 * 什么时候重拍：切歌 / 封面变化时（refresh() 内部 400 ms 节流），以及第一次布局完成后。
 */
package com.tgz02.voice;

import android.app.Activity;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Matrix;
import android.graphics.Outline;
import android.graphics.Paint;
import android.renderscript.Allocation;
import android.renderscript.Element;
import android.renderscript.RenderScript;
import android.renderscript.ScriptIntrinsicBlur;
import android.view.View;
import android.view.ViewOutlineProvider;
import android.widget.LinearLayout;

public final class FrostPanel extends LinearLayout {

    private final Paint bmpPaint = new Paint(Paint.FILTER_BITMAP_FLAG | Paint.ANTI_ALIAS_FLAG);
    private final Paint scrim = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint hair = new Paint(Paint.ANTI_ALIAS_FLAG);

    private Bitmap blurred;
    /** 只从"内容层"取图：栏是浮在内容之上的，拍 decor 会把自己糊进去 */
    private View source;
    private RenderScript rs;
    private ScriptIntrinsicBlur blur;
    private long lastRefreshMs;
    private boolean requested;

    public FrostPanel(Context c)
    {
        super(c);
        setWillNotDraw(false);
        scrim.setColor(Color.argb(138, 255, 255, 255));          /* 半透明白：磨砂的"雾" */
        hair.setColor(Color.argb(28, 0, 0, 0));                   /* 顶边一条极淡分隔线 */
        setClipToOutline(true);
        setOutlineProvider(new ViewOutlineProvider() {
            public void getOutline(View v, Outline o)
            {
                int r = Ui4.dp(getContext(), 16);
                o.setRoundRect(0, 0, v.getWidth(), v.getHeight() + r, r);
            }
        });
    }

    public void setSource(View v) { source = v; }

    /** 切歌/换封面时重拍一次（400 ms 节流），首帧布局完成后也会自动补一次 */
    public void refresh()
    {
        long now = System.currentTimeMillis();
        if (now - lastRefreshMs < 400) return;
        lastRefreshMs = now;
        if (getWidth() <= 0 || getHeight() <= 0) {
            if (!requested) {
                requested = true;
                post(new Runnable() {
                    public void run() { requested = false; lastRefreshMs = 0; refresh(); }
                });
            }
            return;
        }
        capture();
    }

    private void capture()
    {
        Bitmap src = null;
        try {
            Activity act = (Activity) getContext();
            View content = (source != null) ? source : act.getWindow().getDecorView();
            int[] loc = new int[2];
            getLocationInWindow(loc);

            int w = Math.max(16, getWidth() / 6);
            int h = Math.max(6, getHeight() / 6);
            src = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
            Canvas c = new Canvas(src);
            float s = (float) w / getWidth();
            c.scale(s, s);
            /* 把"栏上方同高度的一条"搬进画布：barTop - barHeight .. barTop */
            c.translate(0, -(loc[1] - getHeight()));
            /* 画"内容层"时不把自己算进去：同一消息内隐藏->画->恢复，用户看不到这一帧。
             * 不这样做，模糊图里只有文字没有底色，栏看起来就只是"半透明"，不像磨砂。 */
            int vis = getVisibility();
            setVisibility(INVISIBLE);
            try {
                content.draw(c);
            } finally {
                setVisibility(vis);
            }

            applyBlur(src, 11f);
        } catch (Throwable t) {
            android.util.Log.w("T925MUSIC", "frost capture: " + t);
        } finally {
            if (src != null) src.recycle();
        }
    }

    private void applyBlur(Bitmap bmp, float radius)
    {
        Allocation in = null, out = null;
        Bitmap outBmp = null;
        try {
            if (rs == null) {
                rs = RenderScript.create(getContext());
                blur = ScriptIntrinsicBlur.create(rs, Element.U8_4(rs));
            }
            in = Allocation.createFromBitmap(rs, bmp);
            out = Allocation.createTyped(rs, in.getType());
            blur.setRadius(radius);
            blur.setInput(in);
            blur.forEach(out);
            outBmp = Bitmap.createBitmap(bmp.getWidth(), bmp.getHeight(), Bitmap.Config.ARGB_8888);
            out.copyTo(outBmp);
            if (blurred != null && !blurred.isRecycled()) blurred.recycle();
            blurred = outBmp;
            outBmp = null;
            postInvalidate();
        } catch (Throwable t) {
            android.util.Log.w("T925MUSIC", "frost blur: " + t);
        } finally {
            if (outBmp != null && !outBmp.isRecycled()) outBmp.recycle();
            if (in != null) in.destroy();
            if (out != null) out.destroy();
        }
    }

    @Override protected void onDraw(Canvas canvas)
    {
        int w = getWidth(), h = getHeight();
        Bitmap b = blurred;
        if (b != null && !b.isRecycled()) {
            Matrix m = new Matrix();
            m.setScale((float) w / b.getWidth(), (float) h / b.getHeight());
            canvas.drawBitmap(b, m, bmpPaint);
        }
        canvas.drawRect(0, 0, w, h, scrim);
        canvas.drawRect(0, 0, w, Math.max(1, Ui4.dp(getContext(), 0.5f)), hair);
    }

    @Override protected void onDetachedFromWindow()
    {
        super.onDetachedFromWindow();
        try {
            if (blur != null) { blur.destroy(); blur = null; }
            if (rs != null) { rs.destroy(); rs = null; }
            if (blurred != null && !blurred.isRecycled()) { blurred.recycle(); blurred = null; }
        } catch (Throwable ignored) { }
    }
}
