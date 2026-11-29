/*
 * VipCheckin.java -- T9-29: 每日听歌签到（领 1 天 VIP），端上自己跑。
 *
 * 依据（python 侧 kg/autovip.py + 官方 APK 逆向结论）：服务端不校验播放时长，
 * 只要收到 POST youth.kugou.com/v2/report/listen_song 且 body 里只有 mixsongid，
 * 就按天发放 1 天畅听会员。官方客户端那个"3 分钟"只是本地计时器，不是服务端条件。
 * 所以端上不需要真的静音放 20 秒，直接上报；这一点是照着已验证的结论做的，不是猜的。
 *
 * 调度：BackendService（常驻前台服务）每 15 分钟看一眼，过了目标时间且今天没做过就执行一次；
 * 结果写进 prefs，账号页可见。配置在 files/music.conf：
 *   vip_checkin=1     0 = 关掉自动签到
 *   vip_time=00:05    每天几点之后允许执行
 */
package com.tgz02.voice;

import android.content.Context;
import android.content.SharedPreferences;
import android.util.Log;

final class VipCheckin {

    static final String TAG = "T929VIP";
    private static final String P_DAY = "vip_day";
    private static final String P_RESULT = "vip_result";
    private static final String P_TS = "vip_ts";

    private VipCheckin() { }

    private static SharedPreferences prefs(Context c) {
        return Music.prefs(c);
    }

    /** music.conf: vip_checkin=0 关掉；缺省开 */
    static boolean enabled(Context c) {
        readConf(c);
        return !"0".equals(confEnabled) && !"false".equalsIgnoreCase(confEnabled);
    }

    private static volatile String confEnabled = "1";
    private static volatile String confTime = "00:05";
    private static volatile long confStamp = -1;

    private static void readConf(Context c) {
        try {
            java.io.File f = new java.io.File(c.getFilesDir(), "music.conf");
            if (!f.exists()) return;
            long stamp = f.lastModified() * 31 + f.length();
            if (stamp == confStamp) return;
            String text = KgClient.readAll(new java.io.FileInputStream(f));
            String[] rows = text.split("\n");
            for (int i = 0; i < rows.length; i++) {
                String row = rows[i].trim();
                if (row.length() == 0 || row.startsWith("#") || row.indexOf('=') <= 0) continue;
                String k = row.substring(0, row.indexOf('=')).trim().toLowerCase();
                String v = row.substring(row.indexOf('=') + 1).trim();
                if (k.equals("vip_checkin")) confEnabled = v;
                else if (k.equals("vip_time")) confTime = v;
            }
            confStamp = stamp;
        } catch (Throwable ignored) { }
    }

    /** 今天的状态，给账号页显示 */
    static String statusText(Context c) {
        String today = KgClient.todayString();
        String day = prefs(c).getString(P_DAY, "");
        if (today.equals(day)) {
            String result = prefs(c).getString(P_RESULT, "");
            long ts = prefs(c).getLong(P_TS, 0);
            String when = ts > 0 ? new java.text.SimpleDateFormat("HH:mm").format(new java.util.Date(ts)) : "";
            return "今天已签到" + (when.length() > 0 ? "（" + when + "）" : "")
                    + (result.length() > 0 ? " · " + result : "");
        }
        if (!enabled(c)) return "自动签到已关闭（music.conf vip_checkin=0）";
        return "今天还没签到（每天 " + confTime(c) + " 之后自动一次）";
    }

    static String confTime(Context c) {
        readConf(c);
        return confTime == null ? "00:05" : confTime;
    }

    /**
     * 到点且今天还没做过就执行。可以从任意后台线程调用（内部有网络请求，不要在 UI 线程叫）。
     */
    static synchronized void maybeRun(Context c) {
        if (!enabled(c)) return;
        if (!KgClient.get(c).loggedIn()) return;
        String today = KgClient.todayString();
        if (today.equals(prefs(c).getString(P_DAY, ""))) return;
        if (!afterTargetTime(c)) return;
        Log.i(TAG, "daily check-in starting for " + today);
        doRun(c);
    }

    /** 账号页的「立即签到」：不看时间、不看今天做过没，直接跑一次 */
    static synchronized String runNow(Context c) {
        return doRun(c);
    }

    private static String doRun(Context c) {
        String today = KgClient.todayString();
        KgClient k = KgClient.get(c);
        String result;
        if (!k.loggedIn()) {
            result = "未登录";
        } else if (k.claimedToday()) {
            result = "今天已经领过";
        } else {
            long id = k.pickMixSongId(c);
            if (id <= 0) {
                result = "没有可上报的歌曲";
            } else {
                KgClient.Vip v = k.reportListen(id);
                result = v.note + (v.ok ? "" : "（未成功）");
                Log.i(TAG, "report mixsongid=" + id + " -> ok=" + (v.ok ? 1 : 0)
                        + " already=" + (v.already ? 1 : 0) + " risk=" + (v.riskControl ? 1 : 0)
                        + " note=" + v.note);
            }
        }
        prefs(c).edit()
                .putString(P_DAY, today)
                .putString(P_RESULT, result)
                .putLong(P_TS, System.currentTimeMillis())
                .apply();
        return result;
    }

    private static boolean afterTargetTime(Context c) {
        String t = confTime(c);
        int hh = 0, mm = 5;
        try {
            int colon = t.indexOf(':');
            if (colon > 0) {
                hh = Integer.parseInt(t.substring(0, colon).trim());
                mm = Integer.parseInt(t.substring(colon + 1).trim());
            }
        } catch (Throwable ignored) { }
        java.util.Calendar cal = java.util.Calendar.getInstance();
        int now = cal.get(java.util.Calendar.HOUR_OF_DAY) * 60 + cal.get(java.util.Calendar.MINUTE);
        return now >= hh * 60 + mm;
    }
}
