/*
 * MusicService.java -- T9-25: the native player engine.
 *
 * Design notes (each one is a measured fact from evidence/t9-25, not a guess):
 *
 *  1. CDN urls play directly on MediaPlayer (200 / Range 206), so no audio proxy is needed.
 *     Every play re-resolves, because a url lives for hours only.
 *  2. T9-36: THIS APP DOES NOT CONTROL THE VOLUME ANY MORE. The factory owns STREAM_MUSIC
 *     (it is the only one that answers "把音量调到 30"), and every attempt to "help" --
 *     duck while listening, restore after speech, adopt the volume keys -- turned into a
 *     fight that made the user's own command look broken. Removed at the operator's
 *     request: no ducking, no restoring, no adopting. The one writer left is the volume
 *     bar on the player screen, which is a finger, not a policy.
 *  3. T9-37: the pause on focus STAYS. The factory asks for focus every time it starts
 *     listening, so music stops while the assistant listens and resumes when focus comes
 *     back (measured: focus change=-2 at 10:02:22 -> pause, change=1 at 10:02:28 -> resume).
 *     T9-36 removed this by mistake; the operator restored it by hand with "谁让你把暂停
 *     去掉的". Focus handling = pause/resume only, never the volume.
 *  4. T9-38: who may undo that pause is a state machine (FocusResume, host-tested): a user
 *     pause cancels it, a track switch holds the new track until the assistant is done, and
 *     it fires at most once. The factory does NOT always hand the focus back (measured: it
 *     keeps GAIN_TRANSIENT after a bare wake and the music stayed paused for minutes), so a
 *     small watchdog takes our own pause back once the dialog has been idle for 2 s. That
 *     watchdog only reads state -- it is not a volume guard.
 *  5. This unit has no AEC: with music paused for the assistant the mic is clean, which is
 *     why the pause is kept and the volume is not touched.
 *  5. Playback survives the activity going away, so state lives here, not in the activity:
 *     the UI reads static getters and gets a callback on every change.
 *  6. Single MediaPlayer + a generation counter: switching tracks while prepareAsync() is
 *     still running is the classic crash here, so stale callbacks are dropped by generation.
 */
package com.tgz02.voice;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.media.AudioAttributes;
import android.media.AudioManager;
import android.media.MediaMetadata;
import android.media.MediaPlayer;
import android.media.session.MediaSession;
import android.media.session.PlaybackState;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class MusicService extends Service
        implements MediaPlayer.OnPreparedListener, MediaPlayer.OnCompletionListener,
        MediaPlayer.OnErrorListener, AudioManager.OnAudioFocusChangeListener {

    static final String TAG = "T925MUSIC";
    static final String ACTION_CMD = "com.tgz02.voice.action.MUSIC_CMD";
    static final String EXTRA_CMD = "cmd";
    static final String EXTRA_ARG = "arg";
    static final String EXTRA_VOL = "vol";

    static final int LOOP_OFF = 0, LOOP_ALL = 1, LOOP_ONE = 2;

    /**
     * T9-36 volume policy: there is no policy. The factory sets STREAM_MUSIC (voice
     * "把音量调到 N" is answered by the factory, see route=native intent=volume), the
     * volume keys set it, the player bar below sets it. This service only *reads* it for
     * the bar, and never writes it on its own initiative.
     *
     * History that must not come back: a "restore target on focus gain" guard (it ate the
     * command the user had just spoken), a "duck to 25% while listening" (it made 30 read
     * back as 7), and a "restore after listening" (it jumped the level back up mid-answer).
     */
    static final int MAX_VOLUME = 100;

    /** T9-41：解析失败时最多换几个候选（换的时候界面完全不动，避免"闪一下就换歌"） */
    static final int RESOLVE_TRIES = 6;
    /** T9-44：本轮已确认取不到音源的 hash（同一批"贝乐虎儿歌"整片 status=2） */
    private final java.util.LinkedHashSet<String> badHashes = new java.util.LinkedHashSet<String>();

    /* ------------------------------------------------------------------ state */

    interface Ui { void onMusic(); }

    private static final CopyOnWriteArrayList<Ui> UIS = new CopyOnWriteArrayList<Ui>();
    private static volatile MusicService INSTANCE;

    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService io = Executors.newSingleThreadExecutor();

    private final Object lock = new Object();
    private final ArrayList<Music.Track> queue = new ArrayList<Music.Track>();
    private int index = -1;
    private MediaPlayer mp;
    private int generation;
    private boolean prepared;
    private volatile boolean playing;
    private volatile boolean resolving;
    private volatile String errorText = "";
    private volatile String qualityTag = "";
    private volatile String resolvedQuality = "";
    /** three bad tracks in a row means the queue is unusable -- stop instead of marching on */
    private int consecutiveFailures;
    private Music.Lrc lrc = Music.Lrc.EMPTY;
    private int loopMode = LOOP_ALL;
    private boolean shuffle;
    private long pendingSeekMs = -1;
    /* T9-53：进程被 LMK 杀掉后，恢复时要知道"当时在不在播、播到哪了" */
    private boolean restoreWasPlaying;
    private long restorePosMs;
    /** 恢复后自动续播用的 seek 位置（playAt 成功时才落进 pendingSeekMs） */
    private long autoSeekMs = -1;
    /** 播放期间每 15s 存一次进度，被杀后才能接上 */
    private static final long SAVE_EVERY_MS = 15000L;
    /**
     * T9-57：「用户要它响」这个意图，和"此刻 MediaPlayer 在不在响"是两件事。
     * 切歌瞬间 playing 会短暂为 false（要等 onPrepared），拿 playing 落盘就会出现
     * "被杀时其实在播，恢复出来却是暂停"——实测 12-03 07:28 就是这样（playing=0 pos=1070）。
     * 落盘一律用这个字段：用户暂停/停止才置 false，焦点暂让、切歌都保持 true。
     */
    private volatile boolean wantPlaying;
    /** T9-58：当前队列是否来自"我的喜欢/收藏"歌单；是的话记住放到第几首 */
    private volatile String mineGcid = "";
    private AudioManager am;
    private MediaSession session;
    private NotificationManager nm;

    /* ------------------------------------------------------------------ api */

    static MusicService peek() { return INSTANCE; }

    /** true when the engine is alive (a UI may show real state) */
    static boolean alive() { return INSTANCE != null; }

    /**
     * T9-57: does the persisted state ask for playback to continue?
     * On 12-03 07:28 / 08:02 the system reaped everything and AMS restarted only the
     * activity (launcher); MusicService was never started, so nothing was restored.
     */
    static boolean shouldResumeOnStart(Context c) {
        try {
            String raw = c.getSharedPreferences("music", Context.MODE_PRIVATE)
                    .getString("queue", "");
            if (raw == null || raw.length() == 0) return false;
            return new org.json.JSONObject(raw).optBoolean("playing", false);
        } catch (Throwable t) {
            return false;
        }
    }

    static void addUi(Ui u) { if (u != null) UIS.add(u); }

    static void removeUi(Ui u) { UIS.remove(u); }

    /** fire-and-forget command channel: the UI, the home screen and the voice bus all use it */
    static void send(Context c, String cmd, String arg, int vol) {
        Intent it = new Intent(c, MusicService.class);
        it.setAction(ACTION_CMD);
        it.putExtra(EXTRA_CMD, cmd);
        if (arg != null) it.putExtra(EXTRA_ARG, arg);
        it.putExtra(EXTRA_VOL, vol);
        try {
            /* the app may be in the background when a voice command arrives: on 8.1 a plain
               startService() from there throws, a foreground start does not (onStartCommand
               calls startForeground immediately). */
            if (android.os.Build.VERSION.SDK_INT >= 26) c.startForegroundService(it);
            else c.startService(it);
        } catch (Throwable t) {
            Log.w(TAG, "startService failed: " + t);
        }
    }

    /** a queue handed over by a screen; only used until the service exists in this process */
    private static volatile List<Music.Track> PENDING;
    private static volatile int PENDING_AT;

    /**
     * Play a queue a screen just fetched. A track list does not fit through an Intent, and
     * the service may not exist yet, so: same process -> call it directly; otherwise stash
     * the list in a static slot and let the freshly created service pick it up.
     */
    static void playTracks(Context c, List<Music.Track> tracks, int at) {
        if (tracks == null || tracks.isEmpty()) return;
        MusicService s = INSTANCE;
        if (s != null) {
            s.playList(tracks, at);
            return;
        }
        PENDING = new ArrayList<Music.Track>(tracks);
        PENDING_AT = at;
        send(c, "pending", null, -1);
    }

    /* reads for the UI -- safe to call from any thread, never blocks */

    static Music.Track currentTrack() {
        MusicService s = INSTANCE;
        if (s == null) return null;
        synchronized (s.lock) {
            if (s.index < 0 || s.index >= s.queue.size()) return null;
            return s.queue.get(s.index);
        }
    }

    static List<Music.Track> queueSnapshot() {
        MusicService s = INSTANCE;
        ArrayList<Music.Track> out = new ArrayList<Music.Track>();
        if (s == null) return out;
        synchronized (s.lock) { out.addAll(s.queue); }
        return out;
    }

    static int indexNow() { MusicService s = INSTANCE; return s == null ? -1 : s.index; }

    static boolean isPlaying() { MusicService s = INSTANCE; return s != null && s.playing; }

    static boolean isResolving() { MusicService s = INSTANCE; return s != null && s.resolving; }

    static Music.Lrc lyricNow() {
        MusicService s = INSTANCE;
        return s == null ? Music.Lrc.EMPTY : s.lrc;
    }

    static String qualityNow() { MusicService s = INSTANCE; return s == null ? "" : s.qualityTag; }

    static String errorNow() { MusicService s = INSTANCE; return s == null ? "" : s.errorText; }

    static int loopNow() { MusicService s = INSTANCE; return s == null ? LOOP_ALL : s.loopMode; }

    static boolean shuffleNow() { MusicService s = INSTANCE; return s != null && s.shuffle; }

    /** the bar reads the real stream: whatever the factory or the keys set is what you see */
    static int volumeNow()
    {
        MusicService s = INSTANCE;
        if (s != null && s.am != null) {
            try {
                return Math.max(0, Math.min(MAX_VOLUME,
                        s.am.getStreamVolume(AudioManager.STREAM_MUSIC)));
            } catch (Throwable ignored) { }
        }
        return 0;
    }

    /**
     * getDuration()/getCurrentPosition() are only legal in the prepared/started states.
     * Calling them while prepareAsync() runs makes MediaPlayerNative raise error(-38), which
     * arrives in onError() and used to look like "this track cannot play" -- it skipped
     * perfectly good songs. The 200ms UI tick was hitting that window on every switch.
     * Before the player is ready we answer from the metadata the search result already has.
     */
    static long positionMs() {
        MusicService s = INSTANCE;
        if (s == null || s.mp == null || !s.prepared) return 0;
        try { return s.mp.getCurrentPosition(); } catch (Throwable t) { return 0; }
    }

    static long durationMs() {
        MusicService s = INSTANCE;
        if (s != null && s.mp != null && s.prepared) {
            try { return s.mp.getDuration(); } catch (Throwable t) { return 0; }
        }
        Music.Track t = currentTrack();
        return (t != null && t.durationSec > 0) ? t.durationSec * 1000L : 0;
    }

    /* -------------------------------------------------------------- lifecycle */

    @Override public void onCreate()
    {
        super.onCreate();
        INSTANCE = this;
        am = (AudioManager) getSystemService(Context.AUDIO_SERVICE);
        nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
        shuffle = getSharedPreferences("music", MODE_PRIVATE).getBoolean("shuffle", false);
        loopMode = getSharedPreferences("music", MODE_PRIVATE).getInt("loop", LOOP_ALL);
        buildChannel();
        buildSession();
        startResumeWatch();
        restoreQueue();
        Log.i(TAG, "service created vol=" + volumeNow() + " (volume owned by the factory, T9-36)"
                + " loop=" + loopMode + " shuffle=" + (shuffle ? 1 : 0));

        /* T9-53：被 LMK 杀掉后系统会重启本服务（START_STICKY）。上次在播就接着播，
         * 否则用户听到的就是"音乐莫名其妙停了"。 */
        if (restoreWasPlaying && index >= 0 && index < queue.size()) {
            Music.Track t = queue.get(index);
            Log.i(TAG, "auto-resume after kill: index=" + index + " pos=" + restorePosMs
                    + " title=" + (t == null ? "?" : t.title()));
            Tgz02App.appendDiag(this, "music=auto-resume index=" + index + " pos=" + restorePosMs);
            autoSeekMs = restorePosMs;
            restoreWasPlaying = false;
            playAt(index);
        }
        /* 播放期间定时存进度（被杀后最多回退 15s） */
        main.removeCallbacks(saveTick);
        main.postDelayed(saveTick, SAVE_EVERY_MS);
    }

    /** T9-53：每 15s 把队列+进度写一次，只写正在播的时候 */
    private final Runnable saveTick = new Runnable() {
        public void run() {
            /* T9-57: always reschedule -- the old version stopped forever after the first
             * tick that happened while paused, and from then on nothing was persisted. */
            if (wantPlaying) persistQueue();
            main.postDelayed(this, SAVE_EVERY_MS);
        }
    };

    @Override public int onStartCommand(Intent intent, int flags, int startId)
    {
        startForeground(0x7A12, notification());
        if (intent == null) return START_STICKY;
        String cmd = intent.getStringExtra(EXTRA_CMD);
        String arg = intent.getStringExtra(EXTRA_ARG);
        int vol = intent.getIntExtra(EXTRA_VOL, -1);
        if (cmd != null) run(cmd, arg, vol);
        return START_STICKY;
    }

    @Override public IBinder onBind(Intent intent) { return null; }

    @Override public void onDestroy()
    {
        Log.i(TAG, "service destroyed (gate[" + resumeGate.describe() + "])");
        /* T9-38 rule 4: nothing may come back to life after the service is gone */
        resumeGate.disarm();
        startPaused = false;
        /* T9-53：正常退出（用户点停/主动 stop）要把 playing=false 落盘，
         * 否则下一次进程重启会被误判成"上次在播"而自动放起来。 */
        main.removeCallbacks(saveTick);
        persistQueue();
        if (resumeWatch != null) { resumeWatch.interrupt(); resumeWatch = null; }
        destroyPlayer();
        abandonFocus();
        if (session != null) { try { session.release(); } catch (Throwable ignored) { } }
        UIS.clear();
        INSTANCE = null;
        super.onDestroy();
    }

    /* ---------------------------------------------------------------- commands */

    private void run(String cmd, String arg, int vol)
    {
        Log.i(TAG, "cmd=" + cmd + " arg=" + (arg == null ? "" : arg) + " vol=" + vol);
        if ("play".equals(cmd)) {
            if (arg != null && arg.trim().length() > 0) playQuery(arg.trim());
            else resume();
        } else if ("playlist".equals(cmd)) {
            playPlaylist(arg);                     /* 歌单名 -> 整单入队 */
        } else if ("pause".equals(cmd)) {
            pause();
        } else if ("resume".equals(cmd)) {
            resume();
        } else if ("toggle".equals(cmd)) {
            if (playing) pause(); else resume();
        } else if ("next".equals(cmd)) {
            next(false);
        } else if ("prev".equals(cmd)) {
            prev();
        } else if ("stop".equals(cmd)) {
            /* T9-38: an explicit stop ends the whole story, including any pending resume */
            resumeGate.disarm();
            startPaused = false;
            wantPlaying = false;         /* T9-57: explicit stop means do not resume */
            persistQueue();
            stopSelf();
        } else if ("probe".equals(cmd)) {
            probe(arg);                    /* T9-41: 诊断用：逐个解析前 N 个搜索结果的直链 */
        } else if ("vol".equals(cmd)) {
            /* a finger on the player's volume bar -- the only place this app writes the
             * stream, and it is an explicit gesture, not a policy (T9-36) */
            int want = vol >= 0 ? vol : volumeNow() + (arg == null ? 0 : parseInt(arg, 0));
            setVolumeByUser(want);
        } else if ("loop".equals(cmd)) {
            setLoop((loopMode + 1) % 3);
        } else if ("shuffle".equals(cmd)) {
            setShuffle(!shuffle);
        } else if ("seek".equals(cmd)) {
            seekTo(parseInt(arg, 0));
        } else if ("reload".equals(cmd)) {
            if (index >= 0) playAt(index);
        } else if ("pending".equals(cmd)) {
            List<Music.Track> p = PENDING;
            int at = PENDING_AT;
            PENDING = null;
            if (p != null && !p.isEmpty()) playList(p, at);
        }
    }

    private static int parseInt(String s, int dflt) {
        try { return Integer.parseInt(s.trim()); } catch (Throwable t) { return dflt; }
    }

    /**
     * T9-51：点歌入口的三条路，按顺序判断
     *   1) 「我的喜欢 / 我的收藏」 -> 直接读自己的歌单，绝不拿去搜歌
     *   2) 歌单锚定（默认开）     -> 找收录这首歌的歌单：目标歌排第一，后面的歌取自同一歌单
     *   3) 旧行为（playlist_anchor=0 或锚定失败）-> 搜索
     */
    void playQuery(final String q)
    {
        final String kw = q == null ? "" : q.trim();
        if (kw.length() == 0) return;

        int mine = mineKind(kw);
        if (mine != MINE_NONE) {
            Log.i(TAG, "query -> my playlist kind=" + mine + " q=" + kw);
            playMine(mine);
            return;
        }
        if (Music.playlistAnchor(this)) {
            playAnchored(kw);
            return;
        }
        playBySearch(kw, true);
    }

    /** 旧行为：搜什么、把整批结果排进队列（playlist_anchor=0 时使用） */
    void playBySearch(final String kw, final boolean queueAll)
    {
        mineGcid = "";
        resolving = true;
        errorText = "";
        notifyUi();
        io.execute(new Runnable() {
            public void run() {
                final List<Music.Track> hits = Music.Api.search(MusicService.this, kw, 1);
                main.post(new Runnable() {
                    public void run() {
                        resolving = false;
                        if (hits.isEmpty()) {
                            errorText = "没找到「" + kw + "」";
                            Log.w(TAG, "query no hit: " + kw);
                            notifyUi();
                            return;
                        }
                        Music.Track best = pickBest(hits, kw);
                        int at = hits.indexOf(best);
                        /* T9-41：把"搜到什么、选了哪个"打出来 —— 否则无法解释
                         * "为什么放了这首"（搜索结果、打分、索引全靠猜）。 */
                        Log.i(TAG, "search q=" + kw + " hits=" + hits.size()
                                + " pick=" + (at < 0 ? 0 : at) + " -> "
                                + (best == null ? "?" : best.title() + "/" + best.singer)
                                + " top=" + topHits(hits, 5));
                        if (queueAll) {
                            playList(hits, at < 0 ? 0 : at);
                        } else {
                            ArrayList<Music.Track> one = new ArrayList<Music.Track>();
                            one.add(best);
                            playList(one, 0);
                        }
                    }
                });
            }
        });
    }

    /**
     * Score every hit instead of taking the first: "周杰伦 晴天" must not land on a cover by
     * 某音乐站 just because the upstream ordering put it first.
     */
    /**
     * T9-41: rank the hits by "what the user actually said", not by "who uploaded first".
     *
     * Real case: 「黑大婶的苹果香」. The search returned
     *   0: 苹果香 (黑大婶版) / 黑大婶回乡带娃   <- what the user asked for
     *   8: 苹果香 / 杨雯梓                      <- another singer's cover
     * The old score gave 6 to "title appears in the query" for BOTH, and the artist only counted
     * on an exact full-name match, so 杨雯梓 won. Now: whole artist match > artist prefix match
     * > title match, and unrequested DJ/伴奏/翻唱 versions are demoted.
     */
    private static Music.Track pickBest(List<Music.Track> hits, String q)
    {
        String want = q.replace(" ", "");
        Music.Track best = null;
        int bestScore = Integer.MIN_VALUE;
        for (int i = 0; i < hits.size(); i++) {
            Music.Track t = hits.get(i);
            int s = pickScore(t, want);
            if (s > bestScore) { bestScore = s; best = t; }
        }
        return best == null ? hits.get(0) : best;
    }

    /** T9-41: 打分规则（用户说法优先于上传顺序） */
    private static int pickScore(Music.Track t, String want)
    {
        int s = 0;
        String n = t.name == null ? "" : t.name.replace(" ", "");
        String nBase = stripParen(n);
        if (n.length() > 0 && n.equals(want)) s += 12;
        else if (nBase.length() > 0 && nBase.equals(want)) s += 9;
        else if (nBase.length() > 0 && want.contains(nBase)) s += 6;
        else if (nBase.length() > 0 && nBase.contains(want)) s += 4;

        if (t.singer != null && t.singer.length() > 0) {
            String[] parts = t.singer.split("[/、&,，]");
            for (int k = 0; k < parts.length; k++) {
                String p = parts[k].replace(" ", "");
                if (p.length() == 0) continue;
                if (want.contains(p)) { s += 12; break; }            /* 歌手名整段被念到 */
                if (p.length() >= 3 && want.contains(p.substring(0, 3))) { s += 8; break; }
            }
        }
        String wl = want.toLowerCase();
        if (n.contains("DJ") && !wl.contains("dj")) s -= 3;
        if ((n.contains("伴奏") || n.contains("翻唱")) && !want.contains("伴奏") && !want.contains("翻唱")) s -= 3;
        return s;
    }

    /** "苹果香 (黑大婶版)" -> "苹果香"：括号里的版本信息不参与"歌名"比较 */
    private static String stripParen(String s)
    {
        StringBuilder sb = new StringBuilder();
        int depth = 0;
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '(' || c == '（') { depth++; continue; }
            if (c == ')' || c == '）') { if (depth > 0) depth--; continue; }
            if (depth == 0) sb.append(c);
        }
        return sb.toString().trim();
    }

    /* ==================================================== T9-51 歌单锚定播放 */

    /** 「我的喜欢 / 我的收藏」：查自己的歌单，不搜歌 */
    static final int MINE_NONE = 0, MINE_LIKE = 1, MINE_FAV = 2;

    /** 歌单锚定：最多试几个歌单、每个歌单最多取多少首 */
    private static final int ANCHOR_PLAYLIST_TRIES = 4;
    private static final int ANCHOR_TRACK_LIMIT = 200;
    /** 没锚上、且查询不像歌名时，按歌手电台连播多少首 */
    private static final int ARTIST_RADIO_LIMIT = 30;

    /** 命中"我的歌单"的几种说法；带"播放/放/来点"前缀也认 */
    static int mineKind(String q)
    {
        if (q == null) return MINE_NONE;
        String s = norm(q);
        String[] pre = {"播放一下", "播放", "来一首", "来点", "放一下", "放点", "我要听", "我想听", "听一下", "听", "放"};
        boolean changed = true;
        for (int guard = 0; guard < 3 && changed; guard++) {
            changed = false;
            for (int i = 0; i < pre.length; i++) {
                String p = norm(pre[i]);
                if (p.length() > 0 && s.startsWith(p) && s.length() > p.length()) {
                    s = s.substring(p.length());
                    changed = true;
                }
            }
        }
        if (s.equals("我的收藏") || s.equals("收藏夹") || s.equals("收藏的歌")
                || s.equals("我收藏的歌") || s.equals("我的收藏夹")) return MINE_FAV;
        if (s.equals("我的喜欢") || s.equals("我喜欢") || s.equals("我喜欢的歌")
                || s.equals("我喜欢的歌单") || s.equals("我喜欢听的歌")
                || s.equals("我的最爱") || s.equals("我最爱")) return MINE_LIKE;
        if (s.contains("歌单") && s.contains("收藏")) return MINE_FAV;
        if (s.contains("歌单") && s.contains("喜欢")) return MINE_LIKE;
        return MINE_NONE;
    }

    /** 归一化：去空格、全角空格、大小写 */
    static String norm(String s)
    {
        if (s == null) return "";
        return s.replace(" ", "").replace("\u3000", "").replace("\t", "").toLowerCase();
    }

    /** 去重键：去版本词的歌名 + 歌手 */
    static String trackKey(Music.Track t)
    {
        if (t == null) return "";
        return norm(stripParen(t.name == null ? "" : t.name)) + "|" + norm(t.singer);
    }

    /** 「播放我的喜欢 / 我的收藏」：直接读自己的歌单整单入队（不搜歌） */
    void playMine(final int kind)
    {
        resolving = true;
        errorText = "";
        notifyUi();
        io.execute(new Runnable() {
            public void run() {
                final List<Music.Playlist> pls = Music.Api.playlists(MusicService.this);
                final Music.Playlist hit = pickMine(pls, kind);
                if (hit == null) {
                    final String names = playlistNames(pls);
                    main.post(new Runnable() {
                        public void run() {
                            resolving = false;
                            errorText = (kind == MINE_FAV)
                                    ? "没找到「我的收藏」歌单" : "没找到「我喜欢」歌单";
                            Log.w(TAG, "mine missing kind=" + kind + " have=" + names);
                            notifyUi();
                        }
                    });
                    return;
                }
                final List<Music.Track> tracks = Music.Api.tracks(MusicService.this, hit.gcid, 500);
                main.post(new Runnable() {
                    public void run() {
                        resolving = false;
                        if (tracks.isEmpty()) {
                            errorText = "歌单「" + hit.name + "」里没有可播的歌";
                            Log.w(TAG, "mine empty: " + hit.name + " gcid=" + hit.gcid);
                            notifyUi();
                            return;
                        }
                        Log.i(TAG, "mine playlist -> " + hit.name + " gcid=" + hit.gcid
                                + " tracks=" + tracks.size() + " kind=" + kind);
                        /* T9-58: 不要每次都从第 1 首开始。随机开着就随机起点
                         * （与"随机播放"的语义一致），没开随机就接着上次的下一个放。 */
                        int n = tracks.size();
                        int start;
                        int prev = getSharedPreferences("music", MODE_PRIVATE)
                                .getInt("mine_index", -1);
                        if (shuffle) {
                            start = n <= 1 ? 0 : (int) (Math.random() * n);
                            /* T9-58: 连着两次点同一份歌单时，别又落在同一首上 */
                            if (n > 1 && start == prev) start = (start + 1) % n;
                        } else {
                            String g = getSharedPreferences("music", MODE_PRIVATE)
                                    .getString("mine_gcid", "");
                            start = (g.equals(hit.gcid) && prev >= 0 && prev + 1 < n) ? prev + 1 : 0;
                        }
                        mineGcid = hit.gcid;
                        getSharedPreferences("music", MODE_PRIVATE).edit()
                                .putString("mine_gcid", hit.gcid)
                                .putInt("mine_index", start).apply();
                        Log.i(TAG, "mine start index=" + start + "/" + n
                                + " shuffle=" + (shuffle ? 1 : 0));
                        playList(tracks, start);
                    }
                });
            }
        });
    }

    private static Music.Playlist pickMine(List<Music.Playlist> pls, int kind)
    {
        if (pls == null || pls.isEmpty()) return null;
        String[] keys = (kind == MINE_FAV)
                ? new String[]{"收藏", "最爱"}
                : new String[]{"喜欢", "最爱"};
        for (int k = 0; k < keys.length; k++) {
            for (int i = 0; i < pls.size(); i++) {
                String n = pls.get(i).name == null ? "" : pls.get(i).name;
                if (n.contains(keys[k])) return pls.get(i);
            }
        }
        return null;
    }

    private static String playlistNames(List<Music.Playlist> pls)
    {
        if (pls == null || pls.isEmpty()) return "(none)";
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < pls.size(); i++) {
            if (i > 0) sb.append(',');
            sb.append(pls.get(i).name);
        }
        return sb.toString();
    }

    /**
     * T9-51 歌单锚定：「播放黄昏」
     *   searchPlaylists("黄昏") -> 歌单打分 -> 逐个取歌单歌曲 -> 在歌单里找到那首黄昏
     *   -> 队列 = [黄昏] + 洗牌(同歌单其余歌，按 歌名+歌手 去重)
     * 一个歌单都不成 -> fallbackSearch()（歌名像就单曲，否则歌手电台）
     */
    void playAnchored(final String kw)
    {
        mineGcid = "";
        resolving = true;
        errorText = "";
        notifyUi();
        io.execute(new Runnable() {
            public void run() {
                long t0 = System.currentTimeMillis();
                final List<Music.Playlist> pls = Music.Api.searchPlaylists(MusicService.this, kw);
                final List<Music.Playlist> candidates = rankPlaylists(pls, kw, ANCHOR_PLAYLIST_TRIES);
                final Anchor hit = new Anchor();
                StringBuilder trace = new StringBuilder();
                for (int i = 0; i < candidates.size(); i++) {
                    Music.Playlist p = candidates.get(i);
                    List<Music.Track> all = Music.Api.tracks(MusicService.this, p.gcid, ANCHOR_TRACK_LIMIT);
                    int at = findAnchor(all, kw);
                    trace.append(" try").append(i + 1).append('=').append(p.name)
                         .append("(gcid=").append(p.gcid).append(',').append(all.size())
                         .append("首,at=").append(at).append(')');
                    if (at >= 0) { hit.pl = p; hit.all = all; hit.at = at; break; }
                }
                long dt = System.currentTimeMillis() - t0;
                if (hit.pl != null) {
                    final List<Music.Track> q = anchorQueue(hit.all, hit.at);
                    if (q.isEmpty()) {
                        fallbackSearch(kw, "empty-queue");
                        return;
                    }
                    final Music.Track a = q.get(0);
                    Log.i(TAG, "anchor ok q=" + kw + " playlists=" + pls.size()
                            + " pick=" + hit.pl.name + " gcid=" + hit.pl.gcid
                            + " anchor=" + a.title() + "/" + a.singer
                            + " queue=" + q.size() + " took=" + dt + "ms"
                            + " trace:" + trace);
                    main.post(new Runnable() {
                        public void run() {
                            resolving = false;
                            playList(q, 0);
                        }
                    });
                    return;
                }
                Log.w(TAG, "anchor miss q=" + kw + " playlists=" + pls.size()
                        + " tried=" + candidates.size() + " took=" + dt + "ms trace:" + trace);
                fallbackSearch(kw, pls.isEmpty() ? "no-playlist" : "no-anchor");
            }
        });
    }

    /** 锚定失败：歌名像 -> 只放这一首；像歌手/模糊词 -> 去重后连播 */
    private void fallbackSearch(final String kw, final String why)
    {
        final List<Music.Track> hits = Music.Api.search(MusicService.this, kw, 1);
        final Music.Track best = hits.isEmpty() ? null : pickBest(hits, kw);
        final boolean songLike = best != null && titleLike(best.title(), kw);
        final List<Music.Track> q;
        if (hits.isEmpty()) {
            q = new ArrayList<Music.Track>();
        } else if (songLike) {
            q = new ArrayList<Music.Track>();
            q.add(best);
        } else {
            q = dedupTracks(hits, ARTIST_RADIO_LIMIT);
        }
        Log.i(TAG, "fallback q=" + kw + " why=" + why + " hits=" + hits.size()
                + " songlike=" + songLike + " queue=" + q.size()
                + " pick=" + (best == null ? "?" : best.title() + "/" + best.singer));
        main.post(new Runnable() {
            public void run() {
                resolving = false;
                if (q.isEmpty()) {
                    errorText = "没找到「" + kw + "」";
                    Log.w(TAG, "fallback empty: " + kw);
                    notifyUi();
                    return;
                }
                playList(q, 0);
            }
        });
    }

    /** 歌单打分：没有热度字段，只能靠"名字 / 命中 / 首数 / 是否噪声" */
    static int plScore(Music.Playlist p, String kw)
    {
        if (p == null) return Integer.MIN_VALUE;
        String name = norm(p.name);
        String conta = norm(p.contain);
        int s = 0;
        if (conta.length() > 0) s += 2;
        if (conta.equals(kw)) s += 6;                 /* 酷狗明确说：这个歌单收录了这首歌 */
        if (name.contains(kw)) s += 4;
        if (p.count >= 20 && p.count <= 200) s += 2;
        if (p.count > 300) s -= 3; else if (p.count > 200) s -= 1;
        if (noisy(name)) s -= 2;
        return s;
    }

    private static boolean noisy(String name)
    {
        String[] bad = {"抖音", "最火", "热歌", "白噪音", "哄睡", "助眠", "车载", "串烧", "dj", "remix"};
        for (int i = 0; i < bad.length; i++) if (name.contains(bad[i])) return true;
        return false;
    }

    private static List<Music.Playlist> rankPlaylists(List<Music.Playlist> pls, String kw, int max)
    {
        ArrayList<Music.Playlist> out = new ArrayList<Music.Playlist>();
        if (pls == null || pls.isEmpty()) return out;
        final String want = norm(kw);
        ArrayList<Music.Playlist> copy = new ArrayList<Music.Playlist>(pls);
        java.util.Collections.sort(copy, new java.util.Comparator<Music.Playlist>() {
            public int compare(Music.Playlist a, Music.Playlist b) {
                return plScore(b, want) - plScore(a, want);
            }
        });
        for (int i = 0; i < copy.size() && out.size() < max; i++) out.add(copy.get(i));
        return out;
    }

    /** 在歌单里找目标歌：去版本词歌名精确 > 包含；带版本词的降权 */
    static int findAnchor(List<Music.Track> all, String kw)
    {
        if (all == null || all.isEmpty()) return -1;
        final String want = norm(kw);
        if (want.length() == 0) return -1;
        int bestAt = -1, bestScore = 0;
        for (int i = 0; i < all.size(); i++) {
            Music.Track t = all.get(i);
            if (t == null) continue;
            String name = norm(t.name);
            String base = norm(stripParen(t.name == null ? "" : t.name));
            int s = 0;
            if (base.equals(want)) s = 10;
            else if (name.equals(want)) s = 9;
            else if (base.contains(want)) s = 7;
            else if (name.contains(want)) s = 6;
            else if (want.contains(base) && base.length() >= 2) s = 5;
            if (s == 0) continue;
            /* T9-51: 「黑大婶的苹果香」——查询里带了歌手，歌单里同名的其它版本要让位 */
            String rs = norm(t.singer);
            if (rs.length() > 0) {
                if (want.contains(rs)) s += 5;
                else if (rs.length() >= 3 && want.contains(rs.substring(0, 3))) s += 3;
            }
            if (versionWord(name) && !versionWord(want)) s -= 4;
            if (t.durationSec > 0 && t.durationSec < 90) s -= 2;
            if (s > bestScore) { bestScore = s; bestAt = i; }
        }
        return bestAt;
    }

    private static boolean versionWord(String name)
    {
        String[] v = {"dj", "伴奏", "翻唱", "live", "钢琴", "女声", "男声", "吉他", "交响",
                      "remix", "史诗", "合唱", "纯音乐", "片段", "试听", "抖音", "加速", "降调"};
        for (int i = 0; i < v.length; i++) if (name.contains(v[i])) return true;
        return false;
    }

    /** 队列 = [目标歌] + 洗牌(同歌单其余歌，按 歌名+歌手 去重，片段丢掉) */
    static List<Music.Track> anchorQueue(List<Music.Track> all, int at)
    {
        ArrayList<Music.Track> q = new ArrayList<Music.Track>();
        if (all == null || all.isEmpty() || at < 0 || at >= all.size()) return q;
        Music.Track a = all.get(at);
        java.util.LinkedHashSet<String> seen = new java.util.LinkedHashSet<String>();
        q.add(a);
        seen.add(trackKey(a));
        ArrayList<Music.Track> rest = new ArrayList<Music.Track>();
        for (int i = 0; i < all.size(); i++) {
            if (i == at) continue;
            Music.Track t = all.get(i);
            if (t == null) continue;
            if (t.durationSec > 0 && t.durationSec < 60) continue;   /* 片段不进队列 */
            if (seen.add(trackKey(t))) rest.add(t);
        }
        java.util.Collections.shuffle(rest);
        q.addAll(rest);
        return q;
    }

    private static List<Music.Track> dedupTracks(List<Music.Track> hits, int limit)
    {
        ArrayList<Music.Track> out = new ArrayList<Music.Track>();
        if (hits == null) return out;
        java.util.LinkedHashSet<String> seen = new java.util.LinkedHashSet<String>();
        for (int i = 0; i < hits.size() && out.size() < limit; i++) {
            Music.Track t = hits.get(i);
            if (t == null) continue;
            if (t.durationSec > 0 && t.durationSec < 60) continue;
            if (seen.add(trackKey(t))) out.add(t);
        }
        return out;
    }

    /** 查询像不像"歌名"（决定兜底是单曲还是连播） */
    private static boolean titleLike(String title, String kw)
    {
        String base = norm(stripParen(title == null ? "" : title));
        String want = norm(kw);
        if (base.length() == 0 || want.length() == 0) return false;
        return base.equals(want) || base.contains(want) || want.contains(base);
    }

    /** 锚定过程的中间结果（io 线程里填，主线程里读） */
    private static final class Anchor
    {
        Music.Playlist pl;
        List<Music.Track> all;
        int at = -1;
    }
    /** "播放我喜欢的歌单": match a cloud playlist by name, then queue it whole */
    void playPlaylist(final String name)
    {
        mineGcid = "";
        resolving = true;
        notifyUi();
        io.execute(new Runnable() {
            public void run() {
                final List<Music.Playlist> pls = Music.Api.playlists(MusicService.this);
                final Music.Playlist hit = pickPlaylist(pls, name);
                if (hit == null) {
                    main.post(new Runnable() {
                        public void run() {
                            resolving = false;
                            errorText = "没有叫「" + name + "」的歌单";
                            notifyUi();
                        }
                    });
                    return;
                }
                final List<Music.Track> tracks = Music.Api.tracks(MusicService.this, hit.gcid, 500);
                main.post(new Runnable() {
                    public void run() {
                        resolving = false;
                        if (tracks.isEmpty()) {
                            errorText = "歌单「" + hit.name + "」里没有可播的歌";
                            notifyUi();
                            return;
                        }
                        playList(tracks, 0);
                    }
                });
            }
        });
    }

    private static Music.Playlist pickPlaylist(List<Music.Playlist> pls, String name)
    {
        if (pls.isEmpty()) return null;
        String want = (name == null ? "" : name).replace(" ", "");
        for (int i = 0; i < pls.size(); i++) {
            String n = pls.get(i).name == null ? "" : pls.get(i).name.replace(" ", "");
            if (n.equals(want)) return pls.get(i);
        }
        for (int i = 0; i < pls.size(); i++) {
            String n = pls.get(i).name == null ? "" : pls.get(i).name;
            if (n.length() > 0 && (want.contains(n) || n.contains(want))) return pls.get(i);
        }
        /* "我喜欢" is the operator's default when no name is given */
        if (want.length() == 0) {
            for (int i = 0; i < pls.size(); i++) {
                if ("我喜欢".equals(pls.get(i).name)) return pls.get(i);
            }
            return pls.get(0);
        }
        return null;
    }

    void playList(List<Music.Track> tracks, int at)
    {
        if (tracks == null || tracks.isEmpty()) return;
        synchronized (lock) {
            queue.clear();
            queue.addAll(tracks);
        }
        playAt(at < 0 ? 0 : at);
    }

    void playAt(int at) { playAt(at, 0); }

    /**
     * T9-41: resolve BEFORE the UI moves.
     *
     * What the user saw: "显示屏先选了 A，还没出声就换成 B". The player used to switch the
     * queue index, refresh the UI and only then ask the server for a CDN url; when that
     * request failed it skipped to another track, so the screen showed a song that never
     * played. Now the candidate is resolved first (up to RESOLVE_TRIES candidates), and the
     * index / UI / player only change for a track we know we can play.
     *
     * `attempt` is the resolve-retry counter, not a user-visible state.
     */
    private void playAt(final int at, final int attempt)
    {
        final int gen;
        final Music.Track t;
        /* T9-38: a switch decides the playback state, so the gate is settled here. If we are
         * paused only because the factory holds the focus, prepare the new track and start
         * it when the focus comes back (the assistant is still speaking) -- the gate stays
         * armed for exactly that one resume. Otherwise the new track starts immediately and
         * no stale arming may survive the switch. */
        final boolean holdForFocus = resumeGate.armed();
        if (attempt == 0) {
            startPaused = holdForFocus;
            if (!holdForFocus) resumeGate.disarm();
            wantPlaying = true;          /* T9-57: a track switch still means "play it" */
        }
        synchronized (lock) {
            if (at < 0 || at >= queue.size()) { startPaused = false; return; }
            t = queue.get(at);
            gen = ++generation;
        }
        Log.i(TAG, "resolve try #" + (attempt + 1) + ": index=" + at + " title=" + t.title()
                + " hold_for_focus=" + (holdForFocus ? 1 : 0)
                + " gate[" + resumeGate.describe() + "]");
        resolving = true;
        errorText = "";
        notifyUi();

        io.execute(new Runnable() {
            public void run() {
                final Music.Api.Play got = Music.Api.resolvePlay(MusicService.this, t,
                        Music.quality(MusicService.this));
                final Music.Lrc lyr = Music.Api.lyric(MusicService.this, t);
                main.post(new Runnable() {
                    public void run() {
                        if (gen != generation) return;       /* superseded: drop */
                        if (got == null || got.url.length() == 0) {
                            /* T9-44：后端对这个 hash 是**确定性**拒绝（upstream status=2，
                             * 例如整片"贝乐虎儿歌"），同一首重试没有意义，直接换人。 */
                            Log.w(TAG, "resolve failed: index=" + at + " title=" + t.title()
                                    + " singer=" + t.singer + " hash=" + t.hash
                                    + " mix=" + t.mixSongId
                                    + " reason=" + (got == null ? "null" : got.reason)
                                    + " try=" + (attempt + 1) + "/" + RESOLVE_TRIES);
                            noteBad(t);
                            if (attempt + 1 < RESOLVE_TRIES) {
                                playAt(nextCandidateIndex(at, t), attempt + 1);
                                return;
                            }
                            resolving = false;
                            errorText = "这些歌取不到音源（版权/缓存），换个歌名或歌手试试";
                            Log.w(TAG, "resolve gave up after " + RESOLVE_TRIES
                                    + " candidates (bad_hashes=" + badHashes.size()
                                    + ", nothing was switched on screen)");
                            notifyUi();
                            return;
                        }
                        /* 到这里才真正切歌：索引、界面、播放器一起换 */
                        synchronized (lock) { index = at; }
                        if (mineGcid.length() > 0) {
                            getSharedPreferences("music", MODE_PRIVATE).edit()
                                    .putString("mine_gcid", mineGcid).putInt("mine_index", at).apply();
                        }
                        resolving = false;
                        lrc = lyr;
                        resolvedQuality = got.quality;
                        qualityTag = "";
                        prepared = false;
                        playing = false;
                        pendingSeekMs = -1;
                        if (autoSeekMs > 0) {
                            /* T9-53：从上次被杀的位置接着放 */
                            pendingSeekMs = autoSeekMs;
                            Log.i(TAG, "resume seek " + autoSeekMs + "ms on " + t.title());
                            autoSeekMs = -1;
                        }
                        Log.i(TAG, "track switch -> index=" + at + " title=" + t.title()
                                + " quality=" + (got.quality == null ? "" : got.quality)
                                + " hold_for_focus=" + (holdForFocus ? 1 : 0)
                                + " gate[" + resumeGate.describe() + "]");
                        startPlayer(got.url, gen);
                        notifyUi();
                        saveQueue();
                    }
                });
            }
        });
    }

    /** T9-41：前 N 个搜索结果，一行日志（title/singer），便于解释"为什么放了这首" */
    /** T9-41 diagnostic: resolve the first N hits and log each result (and a 128k retry). */
    void probe(final String q)
    {
        if (q == null || q.trim().length() == 0) return;
        io.execute(new Runnable() {
            public void run() {
                final List<Music.Track> hits = Music.Api.search(MusicService.this, q, 1);
                int n = Math.min(hits.size(), 8);
                Log.i(TAG, "probe q=" + q + " hits=" + hits.size() + " testing=" + n);
                for (int i = 0; i < n; i++) {
                    Music.Track t = hits.get(i);
                    Music.Api.Play p1 = Music.Api.resolvePlay(MusicService.this, t,
                            Music.quality(MusicService.this));
                    String r1 = p1.url.length() > 0 ? ("ok/" + p1.quality) : ("FAIL:" + p1.reason);
                    String r2 = "-";
                    if (p1.url.length() == 0) {
                        Music.Api.Play p2 = Music.Api.resolvePlay(MusicService.this, t, "128");
                        r2 = p2.url.length() > 0 ? ("ok/" + p2.quality) : ("FAIL:" + p2.reason);
                    }
                    Log.i(TAG, "probe[" + i + "] " + t.title() + "/" + t.singer
                            + " hash=" + t.hash + " mix=" + t.mixSongId + " -> " + r1
                            + " retry128=" + r2);
                }
                Log.i(TAG, "probe done q=" + q);
            }
        });
    }
    private static String topHits(List<Music.Track> hits, int n)
    {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < hits.size() && i < n; i++) {
            Music.Track t = hits.get(i);
            sb.append(i == 0 ? "" : " | ").append(i).append(":").append(t.title());
            if (t.singer != null && t.singer.length() > 0) sb.append("/").append(t.singer);
        }
        return sb.toString();
    }

    /**
     * T9-44: 下一个候选。顺序仍按搜索相关度，但会避开"已知取不到音源"的：
     *   1) 优先换歌手（同一批"贝乐虎儿歌"整片 upstream status=2，换歌手才有救）；
     *   2) 其次避开本轮已失败的 hash；
     *   3) 都不行才按队列顺序下一个。
     */
    private int nextCandidateIndex(int from, Music.Track failed)
    {
        int n;
        String badSinger = (failed == null || failed.singer == null) ? "" : failed.singer;
        synchronized (lock) { n = queue.size(); }
        if (n <= 1) return 0;

        int firstOk = -1;
        for (int step = 1; step < n; step++) {
            int idx = (from + step) % n;
            Music.Track cand = queue.get(idx);
            if (cand == null) continue;
            if (badHashes.contains(cand.hash)) continue;
            if (firstOk < 0) firstOk = idx;
            String sg = cand.singer == null ? "" : cand.singer;
            if (!sg.equals(badSinger)) return idx;          /* 换歌手：优先 */
        }
        if (firstOk >= 0) return firstOk;
        return (from + 1) % n;
    }

    /** 记下这个 hash 取不到音源（本服务生命周期内有效，最多留 32 条） */
    private void noteBad(Music.Track t)
    {
        if (t == null || t.hash == null || t.hash.length() == 0) return;
        synchronized (lock) {
            badHashes.add(t.hash);
            while (badHashes.size() > 32) {
                java.util.Iterator<String> it = badHashes.iterator();
                if (!it.hasNext()) break;
                it.next();
                it.remove();
            }
        }
    }

    private void startPlayer(String url, int gen)
    {
        if (gen != generation) return;
        try {
            /* Reuse one MediaPlayer for the whole service lifetime. Creating a new one right
               after release() races the previous instance's teardown on this MTK build and
               prepare() then fails with what=-38 (seen in ~half of the track switches). */
            MediaPlayer p = mp;
            if (p == null) {
                p = new MediaPlayer();
                mp = p;
                p.setOnPreparedListener(this);
                p.setOnCompletionListener(this);
                p.setOnErrorListener(this);
            } else {
                try { p.reset(); } catch (Throwable ignored) { }
            }
            p.setAudioAttributes(new AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build());
            p.setWakeMode(this, PowerManager.PARTIAL_WAKE_LOCK);
            p.setDataSource(url);
            p.prepareAsync();
        } catch (Throwable t) {
            errorText = "播放失败：" + t.getClass().getSimpleName();
            Log.w(TAG, "startPlayer: " + t);
            failAndSkip();
        }
    }

    public void onPrepared(MediaPlayer p)
    {
        if (p != mp) { try { p.release(); } catch (Throwable ignored) { } return; }
        prepared = true;
        consecutiveFailures = 0;
        if (pendingSeekMs > 0) {
            p.seekTo((int) pendingSeekMs);
            pendingSeekMs = -1;
        }
        if (startPaused && resumeGate.armed()) {
            /* T9-38: the switch arrived while the factory holds the focus -- hold the new
             * track at position 0 instead of talking over the assistant; the single focus
             * grant resumes it. */
            startPaused = false;
            playing = false;
            Music.Track t0 = currentTrack();
            qualityTag = qualityOf(t0);
            Log.i(TAG, "prepared, holding for focus: " + (t0 == null ? "?" : t0.title())
                    + " gate[" + resumeGate.describe() + "]");
            updateSession(false);
            updateNotification();
            notifyUi();
            saveQueue();
            return;
        }
        startPaused = false;
        requestFocus();
        p.start();
        playing = true;
        wantPlaying = true;              /* T9-57 */
        Music.Track t = currentTrack();
        qualityTag = qualityOf(t);
        Log.i(TAG, "playing: " + (t == null ? "?" : t.title()) + " dur=" + p.getDuration() + "ms"
                + " gate[" + resumeGate.describe() + "]");
        updateSession(true);
        updateNotification();
        notifyUi();
        saveQueue();
    }

    /** the server tells us which tier it actually handed out; fall back to what we asked for */
    private String qualityOf(Music.Track t) {
        if (t == null) return "";
        String rq = resolvedQuality;
        if (rq != null && rq.length() > 0) {
            return ("128".equals(rq) || "320".equals(rq)) ? rq + "k" : rq;
        }
        String q = Music.quality(this);
        return (q == null || q.length() == 0) ? "" : q + "k";
    }

    /**
     * One bad track must not take the queue down with it, and a whole bad queue must not
     * march through 20 songs in 10 seconds: skip after a short delay (this MTK build also
     * needs a breath between two MediaPlayer instances) and give up after three.
     */
    private void failAndSkip()
    {
        consecutiveFailures++;
        /* T9-38 rule 4: a failure owns the state -- nothing may auto-resume on top of it */
        resumeGate.disarm();
        startPaused = false;
        Log.w(TAG, "skip after failure #" + consecutiveFailures);
        if (consecutiveFailures >= 3) {
            consecutiveFailures = 0;
            wantPlaying = false;         /* T9-57: giving up means do not auto-resume later */
            errorText = "这几首都放不了，换个歌单调调";
            releasePlayer();
            playing = false;
            notifyUi();
            return;
        }
        main.postDelayed(new Runnable() {
            public void run() { next(true); }
        }, 500);
    }

    public void onCompletion(MediaPlayer p)
    {
        if (p != mp) return;                 /* already replaced/released */
        if (loopMode == LOOP_ONE) {
            try { p.seekTo(0); p.start(); playing = true; notifyUi(); return; }
            catch (Throwable ignored) { }
        }
        next(true);
    }

    /**
     * T9-53：系统内存吃紧（LMK 之前的最后提醒）——把封面缓存扔掉，尽量别成为下一个被回收的。
     * 实测本机在 critical 压力下连 adj 200 的前台服务都会杀，省 12MB 有实际意义。
     */
    @Override public void onTrimMemory(int level)
    {
        super.onTrimMemory(level);
        if (level >= android.content.ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW) {
            CoverCache.trim();
            Log.i(TAG, "onTrimMemory level=" + level + " -> cover cache evicted");
        }
    }

    public boolean onError(MediaPlayer p, int what, int extra)
    {
        /* release()/reset() on a player that is being swapped out also lands here (errno
           -38 on this MTK build). Only a live player is a real failure -- otherwise one
           skip would cascade through the whole queue, which is exactly what we saw. */
        if (p != mp) return true;
        Log.w(TAG, "player error what=" + what + " extra=" + extra
                + " track=" + (currentTrack() == null ? "?" : currentTrack().title()));
        errorText = "播放出错（" + what + "/" + extra + "）";
        releasePlayer();
        playing = false;
        notifyUi();
        failAndSkip();
        return true;
    }

    void next(boolean auto)
    {
        synchronized (lock) {
            if (queue.isEmpty()) { resumeGate.disarm(); startPaused = false; return; }
            if (shuffle) {
                if (queue.size() == 1) { playAt(0); return; }
                int pick = index;
                for (int tries = 0; tries < 8 && pick == index; tries++) {
                    pick = (int) (Math.random() * queue.size());
                }
                playAt(pick);
                return;
            }
            if (index + 1 < queue.size()) { playAt(index + 1); return; }
            if (loopMode == LOOP_ALL) { playAt(0); return; }
        }
        /* end of queue, no loop: stop but keep the queue for "继续播放" */
        resumeGate.disarm();          /* T9-38 rule 4: our own stop, no auto resume */
        startPaused = false;
        releasePlayer();
        playing = false;
        updateSession(false);
        notifyUi();
    }

    void prev()
    {
        synchronized (lock) {
            if (queue.isEmpty()) { resumeGate.disarm(); startPaused = false; return; }
            if (index > 0) { playAt(index - 1); return; }
            playAt(queue.size() - 1);
        }
    }

    void pause()
    {
        /* T9-38 rule 2: a pause the user asked for owns the state from now on -- the focus
         * grant that arrives when the factory finishes speaking must NOT restart it. */
        resumeGate.disarm();
        pauseInternal("user");
    }

    /** the actual stop, without touching the resume gate (the focus path keeps it armed) */
    private void pauseInternal(String why)
    {
        boolean was = playing;
        if (was) pausedAtMs = System.currentTimeMillis();
        try { if (mp != null && playing) { mp.pause(); playing = false; } } catch (Throwable ignored) { }
        updateSession(false);
        updateNotification();
        notifyUi();
        if ("user".equals(why)) wantPlaying = false;   /* T9-57: only a user pause clears it */
        saveQueue();
        Log.i(TAG, "paused (" + why + "): was_playing=" + (was ? 1 : 0)
                + " gate[" + resumeGate.describe() + "]");
    }

    void resume()
    {
        /* an explicit resume also settles the question: nothing left to auto-resume */
        resumeGate.disarm();
        resumeInternal("user");
    }

    private void resumeInternal(String why)
    {
        if (mp != null && prepared) {
            if (playing) { notifyUi(); return; }          /* T9-38 rule 5: never start twice */
            try { requestFocus(); mp.start(); playing = true; } catch (Throwable ignored) { }
            wantPlaying = true;          /* T9-57: a resume must be persisted too */
            persistQueue();
            updateSession(true);
            updateNotification();
            notifyUi();
            Log.i(TAG, "resumed (" + why + "): gate[" + resumeGate.describe() + "]");
            return;
        }
        /* nothing loaded yet: continue where the queue left off, or start the first track */
        int at = index;
        synchronized (lock) {
            if (queue.isEmpty()) { restoreQueue(); }
            if (!queue.isEmpty()) {
                if (at < 0 || at >= queue.size()) at = 0;
            }
        }
        if (at >= 0) playAt(at);
    }

    void seekTo(int ms)
    {
        if (mp == null || !prepared) return;
        try { mp.seekTo(ms); notifyUi(); } catch (Throwable ignored) { }
    }

    void setLoop(int mode)
    {
        loopMode = (mode % 3 + 3) % 3;
        getSharedPreferences("music", MODE_PRIVATE).edit().putInt("loop", loopMode).apply();
        notifyUi();
    }

    void setShuffle(boolean on)
    {
        shuffle = on;
        getSharedPreferences("music", MODE_PRIVATE).edit().putBoolean("shuffle", on).apply();
        notifyUi();
    }

    /* ------------------------------------------------------------------ focus */

    /**
     * T9-37/T9-38: the pause stays, the volume does not; and the pause is only ever undone
     * when WE caused it.
     *
     * The factory asks for focus every time it starts listening (measured: focus change=-2
     * at 10:02:22, right after the wake word) and gives it back when its answer is over.
     * Pausing on that is wanted behaviour (the operator said so explicitly after T9-36
     * dropped it). Whether it may be resumed is decided by FocusResume, not by a bare flag:
     *
     *   - user pause        -> disarm  -> the grant must leave the music paused
     *   - track change      -> the new track is prepared; if the pause came from the focus
     *                          the gate stays armed, so the grant starts the NEW track
     *   - stop / failure / destroy -> disarm
     *   - grant             -> fires at most once, and only when nothing is playing
     *
     * What is NOT wanted, and stays deleted: touching STREAM_MUSIC. The factory owns the
     * level (it answers "把音量调到30"), so this listener never sets it -- no restore, no
     * duck, no adoption.
     */
    private boolean focusHeld;
    /** T9-38: the whole "may I resume?" policy lives here, and is host-testable */
    private final FocusResume resumeGate = new FocusResume();
    /** T9-38: a track change arrived while we were paused for the factory */
    private boolean startPaused;
    /** T9-38: when the focus pause started (the watchdog needs a floor to avoid racing TTS) */
    private volatile long pausedAtMs;
    /** T9-38: the dialog-idle watchdog (which is NOT a volume guard: it only reads state) */
    private Thread resumeWatch;
    /** 4 samples at 500 ms: the assistant must look idle for two full seconds */
    static final int RESUME_IDLE_SAMPLES = 4;
    static final long RESUME_MIN_PAUSED_MS = 1500;

    private void requestFocus()
    {
        if (am == null) return;
        int r = am.requestAudioFocus(this, AudioManager.STREAM_MUSIC, AudioManager.AUDIOFOCUS_GAIN);
        focusHeld = r == AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
    }

    private void abandonFocus()
    {
        if (am != null && focusHeld) am.abandonAudioFocus(this);
        focusHeld = false;
    }

    public void onAudioFocusChange(int change)
    {
        /* 焦点照旧处理（暂停/继续），音量一个字节都不碰（T9-36）。 */
        Log.i(TAG, "focus change=" + change + " (volume untouched: the factory owns it)");
        if (change == AudioManager.AUDIOFOCUS_LOSS) {
            boolean was = resumeGate.onLostPermanent(playing);
            if (was) pauseInternal("focus-loss");
        } else if (change == AudioManager.AUDIOFOCUS_LOSS_TRANSIENT) {
            boolean was = resumeGate.onLostTransient(playing);
            if (was) pauseInternal("focus-transient");
            else Log.i(TAG, "focus transient while already paused: nothing to pause"
                    + " gate[" + resumeGate.describe() + "]");
        } else if (change == AudioManager.AUDIOFOCUS_GAIN) {
            if (resumeGate.onGain(playing)) resumeInternal("focus-gain");
            else Log.i(TAG, "focus grant: no resume (gate[" + resumeGate.describe()
                    + "] playing=" + (playing ? 1 : 0) + ")");
        }
    }

    /**
     * T9-38: the factory does not always hand the focus back.
     *
     * Measured on 192.168.1.9: after a bare wake it keeps GAIN_TRANSIENT in the focus stack
     * for minutes ("Audio Focus stack: com.alibaba.ailabs.genie.smartapp -- gain:
     * GAIN_TRANSIENT") even though its session is over (factory_talk.log: "exit talk"), so a
     * AUDIOFOCUS_GAIN never arrives and the music we paused for it stays paused forever --
     * "唤醒一下就再也不放歌了".
     *
     * The worker's public status file does say when the assistant is done (measured states:
     * idle -> listening (10:31:11..10:31:23) -> idle). So the pause is taken back when the
     * dialog has looked idle for two seconds, through exactly the same one-shot gate: the
     * grant path and this path cannot both fire, because the gate is consumed by whichever
     * comes first. It never sets the volume (that is the factory's, T9-36).
     */
    private void startResumeWatch()
    {
        if (resumeWatch != null) return;
        resumeWatch = new Thread(new Runnable() {
            public void run() {
                int idleHits = 0;
                while (INSTANCE == MusicService.this) {
                    try { Thread.sleep(500); } catch (InterruptedException e) { return; }
                    try {
                        if (!resumeGate.armed() || playing) { idleHits = 0; continue; }
                        if (System.currentTimeMillis() - pausedAtMs < RESUME_MIN_PAUSED_MS) {
                            idleHits = 0;
                            continue;
                        }
                        if (!"idle".equals(dialogState())) { idleHits = 0; continue; }
                        idleHits++;
                        if (idleHits < RESUME_IDLE_SAMPLES) continue;
                        idleHits = 0;
                        if (!resumeGate.onGain(playing)) continue;
                        Log.i(TAG, "dialog idle for " + (RESUME_IDLE_SAMPLES * 500)
                                + "ms -> take our own pause back gate[" + resumeGate.describe() + "]");
                        main.post(new Runnable() {
                            public void run() { resumeInternal("dialog-idle"); }
                        });
                    } catch (Throwable t) {
                        Log.w(TAG, "resume watch: " + t);
                    }
                }
            }
        }, "t938-resume");
        resumeWatch.setDaemon(true);
        resumeWatch.start();
    }

    /** dialog.state out of the worker's public status file: idle / listening / speaking */
    private String dialogState()
    {
        File f = new File("/data/local/tmp/t9_ui/status.public.json");
        if (!f.exists() || !f.canRead()) return "";
        FileInputStream in = null;
        try {
            in = new FileInputStream(f);
            byte[] buf = new byte[4096];
            int n = in.read(buf);
            if (n <= 0) return "";
            String s = new String(buf, 0, n, "UTF-8");
            int i = s.indexOf("\"dialog\"");
            if (i < 0) return "";
            int j = s.indexOf("\"state\"", i);
            if (j < 0) return "";
            int q1 = s.indexOf('"', s.indexOf(':', j) + 1);
            int q2 = q1 < 0 ? -1 : s.indexOf('"', q1 + 1);
            if (q1 < 0 || q2 < 0) return "";
            return s.substring(q1 + 1, q2);
        } catch (Throwable t) {
            return "";
        } finally {
            if (in != null) try { in.close(); } catch (Throwable ignored) { }
        }
    }

    /** the volume bar under a finger -- the only writer this app has left */
    void setVolumeByUser(int v)
    {
        int want = Math.max(0, Math.min(MAX_VOLUME, v));
        if (am != null) {
            try { am.setStreamVolume(AudioManager.STREAM_MUSIC, want, 0); }
            catch (Throwable t) { Log.w(TAG, "setStreamVolume: " + t); }
        }
        Music.setVolume(this, want);
        Log.i(TAG, "volume set by finger: " + want);
        notifyUi();
    }

    /* ---------------------------------------------------------- persistence */

    /** back to idle, but keep the instance for the next track (see startPlayer) */
    private void releasePlayer()
    {
        MediaPlayer p = mp;
        prepared = false;
        if (p != null) { try { p.reset(); } catch (Throwable ignored) { } }
    }

    /** really let the decoder go: service shutdown only */
    private void destroyPlayer()
    {
        MediaPlayer p = mp;
        mp = null;
        prepared = false;
        if (p != null) {
            try { p.reset(); } catch (Throwable ignored) { }
            try { p.release(); } catch (Throwable ignored) { }
        }
    }

    private void saveQueue()
    {
        try {
            org.json.JSONObject o = new org.json.JSONObject();
            o.put("index", index);
            o.put("playing", playing);
            org.json.JSONArray arr = new org.json.JSONArray();
            synchronized (lock) {
                for (int i = 0; i < queue.size(); i++) arr.put(queue.get(i).toJson());
            }
            o.put("queue", arr);
            o.put("title", currentTrack() == null ? "" : currentTrack().title());
            FileOutputStream fos = new FileOutputStream(new File(getFilesDir(), "play.music.json"));
            try { fos.write(o.toString().getBytes("UTF-8")); } finally { fos.close(); }
            /* T9-28：歌单搜索的默认关键词 —— 服务没在跑（或没在播）时也要有东西可搜 */
            Music.Track cur = currentTrack();
            if (cur != null && cur.title().length() > 0) {
                getSharedPreferences("music", MODE_PRIVATE).edit()
                        .putString("last_title", cur.title())
                        .putLong("last_mixsongid", cur.mixSongId)   /* T9-29 签到上报用 */
                        .apply();
            }
        } catch (Throwable t) {
            Log.w(TAG, "saveQueue: " + t);
        }
        persistQueue();
    }

    private void persistQueue()
    {
        try {
            org.json.JSONObject o = new org.json.JSONObject();
            o.put("index", index);
            org.json.JSONArray arr = new org.json.JSONArray();
            synchronized (lock) {
                /* keep the file small: 60 tracks is plenty for "continue where I was" */
                int from = Math.max(0, index - 5);
                int to = Math.min(queue.size(), from + 60);
                for (int i = from; i < to; i++) arr.put(queue.get(i).toJson());
                o.put("index", Math.max(0, index - from));
            }
            o.put("queue", arr);
            /* T9-53：被杀之后要靠这两项把播放接回去 */
            o.put("playing", wantPlaying);   /* T9-57: persist the intent, not the transient state */
            o.put("pos", positionMs());
            getSharedPreferences("music", MODE_PRIVATE).edit()
                    .putString("queue", o.toString()).apply();
        } catch (Throwable ignored) { }
    }

    private void restoreQueue()
    {
        if (!queue.isEmpty()) return;
        try {
            String raw = getSharedPreferences("music", MODE_PRIVATE).getString("queue", "");
            if (raw == null || raw.length() == 0) return;
            org.json.JSONObject o = new org.json.JSONObject(raw);
            org.json.JSONArray arr = o.optJSONArray("queue");
            if (arr == null) return;
            synchronized (lock) {
                queue.clear();
                for (int i = 0; i < arr.length(); i++) {
                    Music.Track t = Music.Track.fromJson(arr.optJSONObject(i));
                    if (t != null) queue.add(t);
                }
                index = Math.max(0, Math.min(queue.size() - 1, o.optInt("index", 0)));
            }
            restoreWasPlaying = o.optBoolean("playing", false);
            restorePosMs = o.optLong("pos", 0);
            Log.i(TAG, "restored queue: " + queue.size() + " tracks, index=" + index
                    + " playing=" + (restoreWasPlaying ? 1 : 0) + " pos=" + restorePosMs);
        } catch (Throwable t) {
            Log.w(TAG, "restoreQueue: " + t);
        }
    }

    /* ----------------------------------------------------------- notification */

    /* T9-42：厂商控制中心是否按通道重要性过滤？先用 DEFAULT 试（问题调查中，见 evidence） */
    private static final String CHANNEL = "tg-music-2";

    private void buildChannel()
    {
        if (android.os.Build.VERSION.SDK_INT < 26) return;
        NotificationChannel ch = new NotificationChannel(CHANNEL, "音乐播放",
                NotificationManager.IMPORTANCE_DEFAULT);
        ch.setShowBadge(false);
        nm.createNotificationChannel(ch);
    }

    /**
     * T9-42: 这台机器的"下拉"其实是厂商的控制中心（只有开关和亮度/音量），**不渲染任何通知**，
     * 所以通知在哪儿都看不到。能做的是把它做成一条真正合格的媒体通知（MediaStyle + 三个动作 +
     * 公开可见），这样：任何会显示通知的 SystemUI / 锁屏 / 投屏都能直接控歌；
     * 同时它也仍然是前台服务的锚点（进程不被回收）。
     */
    private Notification notification()
    {
        Music.Track t = currentTrack();
        String title = t == null ? "音乐" : t.title();
        String text = t == null ? "说「播放晴天」开始" : t.sub();
        Intent open = new Intent(this, MusicActivity.class);
        open.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        PendingIntent pi = PendingIntent.getActivity(this, 1, open,
                PendingIntent.FLAG_UPDATE_CURRENT);
        Notification.Builder b = android.os.Build.VERSION.SDK_INT >= 26
                ? new Notification.Builder(this, CHANNEL)
                : new Notification.Builder(this);
        b.setContentTitle(title).setContentText(text)
                .setSmallIcon(android.R.drawable.ic_media_play)
                .setContentIntent(pi).setOngoing(playing).setOnlyAlertOnce(true)
                .setShowWhen(false)
                .setVisibility(Notification.VISIBILITY_PUBLIC);
        /* 三个动作都能直接落到服务里（命令通道和界面按钮完全一样） */
        b.addAction(new Notification.Action.Builder(
                android.graphics.drawable.Icon.createWithResource(this,
                        android.R.drawable.ic_media_previous),
                "上一首", cmdPending(11, "prev")).build());
        b.addAction(new Notification.Action.Builder(
                android.graphics.drawable.Icon.createWithResource(this,
                        playing ? android.R.drawable.ic_media_pause : android.R.drawable.ic_media_play),
                playing ? "暂停" : "播放", cmdPending(12, playing ? "pause" : "resume")).build());
        b.addAction(new Notification.Action.Builder(
                android.graphics.drawable.Icon.createWithResource(this,
                        android.R.drawable.ic_media_next),
                "下一首", cmdPending(13, "next")).build());
        if (session != null) {
            try {
                b.setStyle(new Notification.MediaStyle()
                        .setMediaSession(session.getSessionToken())
                        .setShowActionsInCompactView(0, 1, 2));
            } catch (Throwable ignored) { }
        }
        return b.build();
    }

    /** 通知栏按钮 -> 同一条命令通道（不新开路径，行为与界面按钮一致） */
    private PendingIntent cmdPending(int code, String cmd)
    {
        Intent it = new Intent(this, MusicService.class);
        it.setAction(ACTION_CMD);
        it.putExtra(EXTRA_CMD, cmd);
        return PendingIntent.getService(this, code, it, PendingIntent.FLAG_UPDATE_CURRENT);
    }

    private void updateNotification()
    {
        try { nm.notify(0x7A12, notification()); } catch (Throwable ignored) { }
    }

    /* --------------------------------------------------------- media session */

    private void buildSession()
    {
        try {
            session = new MediaSession(this, "tg-music");
            session.setFlags(MediaSession.FLAG_HANDLES_MEDIA_BUTTONS
                    | MediaSession.FLAG_HANDLES_TRANSPORT_CONTROLS);
            session.setActive(true);
        } catch (Throwable t) {
            Log.w(TAG, "session: " + t);
        }
    }

    private void updateSession(boolean isPlaying)
    {
        if (session == null) return;
        try {
            Music.Track t = currentTrack();
            if (t != null) {
                session.setMetadata(new MediaMetadata.Builder()
                        .putString(MediaMetadata.METADATA_KEY_TITLE, t.title())
                        .putString(MediaMetadata.METADATA_KEY_ARTIST, t.singer)
                        .putString(MediaMetadata.METADATA_KEY_ALBUM, t.album)
                        .putLong(MediaMetadata.METADATA_KEY_DURATION, durationMs())
                        .build());
            }
            PlaybackState.Builder b = new PlaybackState.Builder()
                    .setActions(PlaybackState.ACTION_PLAY | PlaybackState.ACTION_PAUSE
                            | PlaybackState.ACTION_PLAY_PAUSE | PlaybackState.ACTION_STOP
                            | PlaybackState.ACTION_SKIP_TO_NEXT
                            | PlaybackState.ACTION_SKIP_TO_PREVIOUS);
            b.setState(isPlaying ? PlaybackState.STATE_PLAYING : PlaybackState.STATE_PAUSED,
                    positionMs(), 1f);
            session.setPlaybackState(b.build());
        } catch (Throwable ignored) { }
    }

    private void notifyUi()
    {
        main.post(new Runnable() {
            public void run() {
                for (int i = 0; i < UIS.size(); i++) {
                    Ui u = UIS.get(i);
                    try { u.onMusic(); } catch (Throwable ignored) { }
                }
            }
        });
    }
}
