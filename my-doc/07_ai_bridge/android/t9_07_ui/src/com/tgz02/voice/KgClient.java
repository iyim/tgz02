/*
 * KgClient.java -- T9-27: the KuGou protocol, on the device.
 *
 * Why this file exists: until now the player asked the operator's PC (the python
 * kugou-web service) for search / playlists / resolve / lyrics, so the speaker was useless
 * whenever that PC was off. Everything the PC did for the player is done here instead:
 * signing, the gateway calls, privilege -> quality decision, tracker, lyric decode, QR login.
 *
 * Ported call by call from kg/client.py, kg/sign.py, kg/crypto.py, kg/lyrics.py. When an
 * upstream call is added there, mirror it here -- the two must stay behaviourally equal.
 *
 * Nothing here runs on the main thread: every public method blocks.
 */
package com.tgz02.voice;

import android.content.Context;
import android.util.Base64;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.TreeMap;

final class KgClient {

    private static final String UA_ANDROID = "Android15-1070-11083-46-0-DiscoveryDRADProtocol-wifi";
    private static final String BASE = "https://gateway.kugou.com";
    private static final String BASE_LOGIN = "https://login-user.kugou.com";
    private static final String BASE_LYRIC = "https://lyrics.kugou.com";

    private static KgClient INSTANCE;

    static KgClient get(Context c) {
        if (INSTANCE == null) INSTANCE = new KgClient(c.getApplicationContext());
        return INSTANCE;
    }

    /* ------------------------------------------------------------------ state */

    private final Context ctx;
    final boolean lite = true;
    final int appid = KgSign.LITE_APPID;
    final int clientver = KgSign.LITE_CLIENTVER;

    private String guid = KgSign.newGuid();
    private String mid = "";
    private String dfid = "-";
    private final String uuid = "-";
    private final String dev = "EchoMusic";

    private String token = "";
    private long userId;
    private String nickname = "";
    private int vipType;

    private String ticket = "";
    private long ticketExp;
    private final HashMap<String, JSONObject> privCache = new HashMap<String, JSONObject>();
    private final HashMap<String, Long> privExp = new HashMap<String, Long>();
    private final HashMap<String, String[]> urlCache = new HashMap<String, String[]>();
    private final HashMap<String, Long> urlExp = new HashMap<String, Long>();

    private KgClient(Context c) {
        ctx = c;
        mid = KgSign.calculateMid(guid);
        load();
    }

    /* ------------------------------------------------------------ persistence */

    private File store() {
        return new File(ctx.getFilesDir(), "kugou.json");
    }

    private void load() {
        try {
            File f = store();
            if (!f.exists()) return;
            String raw = readAll(new FileInputStream(f));
            JSONObject o = new JSONObject(raw);
            guid = o.optString("guid", guid);
            mid = KgSign.calculateMid(guid);
            dfid = o.optString("dfid", dfid);
            token = o.optString("token", "");
            userId = o.optLong("userid", 0);
            nickname = o.optString("nickname", "");
            vipType = o.optInt("vip_type", 0);
        } catch (Throwable t) {
            Music.logw("kg.load", t);
        }
    }

    private void save() {
        try {
            JSONObject o = new JSONObject();
            o.put("guid", guid);
            o.put("dfid", dfid);
            o.put("token", token);
            o.put("userid", userId);
            o.put("nickname", nickname);
            o.put("vip_type", vipType);
            FileOutputStream fos = new FileOutputStream(store());
            try { fos.write(o.toString().getBytes("UTF-8")); } finally { fos.close(); }
        } catch (Throwable t) {
            Music.logw("kg.save", t);
        }
    }

    boolean loggedIn() { return token != null && token.length() > 0; }

    String nickname() { return nickname; }

    int vipType() { return vipType; }

    long userId() { return userId; }

    void logout() {
        token = "";
        userId = 0;
        nickname = "";
        vipType = 0;
        ticket = "";
        ticketExp = 0;
        privCache.clear();
        urlCache.clear();
        save();
    }

    /* ------------------------------------------------------------------ http */

    private static final int SIGN_ANDROID = 0, SIGN_WEB = 1;

    private TreeMap<String, Object> defaults() {
        TreeMap<String, Object> p = new TreeMap<String, Object>();
        p.put("dfid", dfid);
        p.put("mid", mid);
        p.put("uuid", uuid);
        p.put("appid", Integer.valueOf(appid));
        p.put("clientver", Integer.valueOf(clientver));
        p.put("clienttime", Long.valueOf(System.currentTimeMillis() / 1000));
        if (loggedIn()) {
            p.put("token", token);
            p.put("userid", Long.valueOf(userId));
        }
        return p;
    }

    /**
     * One signed request. `body` is the exact POST payload (its bytes are part of the
     * signature, so it must not be re-serialised afterwards).
     */
    private JSONObject request(String base, String path, String method,
                               TreeMap<String, Object> params, String body, String router,
                               int signMode, boolean encryptKey) throws Exception
    {
        return request(base, path, method, params, body, router, signMode, encryptKey, false);
    }

    private JSONObject request(String base, String path, String method,
                               TreeMap<String, Object> params, String body, String router,
                               int signMode, boolean encryptKey, boolean clearDefaults)
            throws Exception
    {
        TreeMap<String, Object> merged = clearDefaults
                ? new TreeMap<String, Object>() : defaults();
        if (params != null) merged.putAll(params);

        if (encryptKey) {
            String hash = String.valueOf(merged.get("hash") == null ? "" : merged.get("hash"));
            Object mx = merged.get("mid");
            Object ux = merged.get("userid");
            Object ax = merged.get("appid");
            merged.put("key", KgSign.signKey(hash,
                    mx == null ? mid : String.valueOf(mx),
                    ux == null ? 0 : parseLong(String.valueOf(ux), 0),
                    ax == null ? appid : (int) parseLong(String.valueOf(ax), appid), lite));
        }

        byte[] bodyBytes = (body == null || body.length() == 0) ? new byte[0]
                : body.getBytes("UTF-8");
        String signature = signMode == SIGN_WEB
                ? KgSign.signatureWeb(merged, body == null ? "" : body)
                : KgSign.signatureAndroid(merged, bodyBytes, lite);
        merged.put("signature", signature);

        StringBuilder q = new StringBuilder();
        for (String k : merged.keySet()) {
            if (q.length() > 0) q.append('&');
            q.append(enc(k)).append('=').append(enc(KgSign.stringify(merged.get(k))));
        }
        String target = base + path + "?" + q;

        HttpURLConnection conn = null;
        InputStream in = null;
        try {
            conn = (HttpURLConnection) new URL(target).openConnection();
            conn.setConnectTimeout(8000);
            conn.setReadTimeout(20000);
            conn.setRequestMethod(method);
            conn.setRequestProperty("User-Agent", UA_ANDROID);
            conn.setRequestProperty("dfid", String.valueOf(merged.get("dfid")));
            conn.setRequestProperty("mid", String.valueOf(merged.get("mid")));
            conn.setRequestProperty("clienttime", String.valueOf(merged.get("clienttime")));
            conn.setRequestProperty("kg-rc", "1");
            conn.setRequestProperty("kg-thash", "5d816a0");
            conn.setRequestProperty("kg-rec", "1");
            conn.setRequestProperty("kg-rf", "B9EDA08A64250DEFFBCADDEE00F8F25F");
            conn.setRequestProperty("Accept", "*/*");
            if (router != null) conn.setRequestProperty("x-router", router);
            if (bodyBytes.length > 0) {
                conn.setDoOutput(true);
                conn.setRequestProperty("Content-Type", "application/json");
                conn.getOutputStream().write(bodyBytes);
                conn.getOutputStream().flush();
                conn.getOutputStream().close();
            }
            int code = conn.getResponseCode();
            in = code >= 400 ? conn.getErrorStream() : conn.getInputStream();
            String text = readAll(in);
            if (text == null || text.length() == 0) {
                throw new IllegalStateException("empty response HTTP " + code + " for " + path);
            }
            return new JSONObject(text);
        } finally {
            if (in != null) try { in.close(); } catch (Throwable ignored) { }
            if (conn != null) try { conn.disconnect(); } catch (Throwable ignored) { }
        }
    }

    private JSONObject get(String base, String path, TreeMap<String, Object> params,
                           String router) throws Exception
    {
        return request(base, path, "GET", params, null, router, SIGN_ANDROID, false);
    }

    private JSONObject post(String base, String path, TreeMap<String, Object> params,
                            JSONObject body, String router) throws Exception
    {
        return request(base, path, "POST", params, body == null ? "" : body.toString(),
                router, SIGN_ANDROID, false);
    }

    /* --------------------------------------------------------------- account */

    /** /v3/get_my_info — also the token liveness probe (20018 = dead) */
    private JSONObject myInfo() throws Exception {
        long now = System.currentTimeMillis() / 1000;
        JSONObject payload = new JSONObject();
        JSONObject p = new JSONObject();
        try {
            p.put("token", token);
            p.put("clienttime", now);
        } catch (Throwable ignored) { }
        String enc = KgRsa.rawEncrypt(p.toString(), lite).toUpperCase();
        payload.put("visit_time", now);
        payload.put("usertype", 1);
        payload.put("p", enc);
        payload.put("userid", userId);
        TreeMap<String, Object> q = new TreeMap<String, Object>();
        q.put("plat", Integer.valueOf(1));
        return post(BASE, "/v3/get_my_info", q, payload, "usercenter.kugou.com");
    }

    /** returns true when the stored token is still good; refreshes nickname/vip */
    boolean sessionCheck(boolean force) {
        if (!loggedIn()) return false;
        try {
            JSONObject body = myInfo();
            JSONObject data = body.optJSONObject("data");
            if (body.optInt("status", 0) == 1 && data != null) {
                userId = data.optLong("userid", userId);
                nickname = data.optString("nickname", nickname);
                vipType = data.optInt("vip_type", 0);
                save();
                return true;
            }
            int code = body.optInt("error_code", 0);
            if (code == 20018 || code == 51002) logout();
            return false;
        } catch (Throwable t) {
            Music.logw("kg.session", t);
            return loggedIn();      /* network trouble is not "logged out" */
        }
    }

    /* ------------------------------------------------------------- qr login */

    static final class Qr {
        String key = "", url = "", status = "";
        boolean loggedIn;
    }

    Qr qrStart() {
        Qr out = new Qr();
        try {
            TreeMap<String, Object> q = new TreeMap<String, Object>();
            q.put("appid", Integer.valueOf(1001));
            q.put("type", Integer.valueOf(1));
            q.put("plat", Integer.valueOf(4));
            q.put("qrcode_txt", "https://h5.kugou.com/apps/loginQRCode/html/index.html?appid="
                    + appid + "&");
            q.put("srcappid", Integer.valueOf(KgSign.SRCAPPID));
            JSONObject body = request(BASE_LOGIN, "/v2/qrcode", "GET", q, null, null,
                    SIGN_WEB, false);
            JSONObject data = body.optJSONObject("data");
            out.key = data == null ? "" : data.optString("qrcode", "");
            out.url = "https://h5.kugou.com/apps/loginQRCode/html/index.html?qrcode=" + out.key;
        } catch (Throwable t) {
            Music.logw("kg.qr", t);
        }
        return out;
    }

    Qr qrCheck(String key) {
        Qr out = new Qr();
        try {
            TreeMap<String, Object> q = new TreeMap<String, Object>();
            q.put("plat", Integer.valueOf(4));
            q.put("appid", Integer.valueOf(appid));
            q.put("srcappid", Integer.valueOf(KgSign.SRCAPPID));
            q.put("qrcode", key);
            q.put("dev", dev);
            JSONObject body = request(BASE_LOGIN, "/v2/get_userinfo_qrcode", "GET", q, null,
                    null, SIGN_WEB, false);
            JSONObject data = body.optJSONObject("data");
            if (data == null) return out;
            out.status = String.valueOf(data.optInt("status", 0));
            if ("4".equals(out.status)) {
                token = data.optString("token", "");
                userId = data.optLong("userid", 0);
                save();
                sessionCheck(true);
                out.loggedIn = true;
            }
        } catch (Throwable t) {
            Music.logw("kg.qrcheck", t);
        }
        return out;
    }

    /* ---------------------------------------------------------------- search */

    List<Music.Track> search(String kw, int page) {
        ArrayList<Music.Track> out = new ArrayList<Music.Track>();
        try {
            TreeMap<String, Object> q = new TreeMap<String, Object>();
            q.put("keyword", kw);
            q.put("page", Integer.valueOf(page));
            q.put("pagesize", Integer.valueOf(30));
            q.put("platform", "AndroidFilter");
            q.put("iscorrection", Integer.valueOf(1));
            q.put("privilegefilter", Integer.valueOf(0));
            q.put("area_code", Integer.valueOf(1));
            q.put("dopicfull", Integer.valueOf(1));
            if (lite) q.put("clientver", Integer.valueOf(201));
            JSONObject body = get(BASE, "/v2/search/song", q, "complexsearch.kugou.com");
            if (body.optInt("status", 0) != 1) return out;
            JSONObject data = body.optJSONObject("data");
            JSONArray lists = data == null ? null : data.optJSONArray("lists");
            if (lists == null) return out;
            for (int i = 0; i < lists.length(); i++) {
                JSONObject s = lists.optJSONObject(i);
                if (s == null) continue;
                Music.Track t = new Music.Track();
                t.name = s.optString("SongName", s.optString("FileName", ""));
                t.singer = s.optString("SingerName", "");
                t.album = s.optString("AlbumName", "");
                t.hash = s.optString("FileHash", "").toUpperCase();
                t.mixSongId = s.optLong("MixSongID", s.optLong("EMixSongID", 0));
                t.durationSec = s.optInt("Duration", 0);
                String img = s.optString("Image", "");
                if (img.length() == 0) img = s.optString("AlbumImage", "");
                t.cover = img.replace("{size}", "480");
                if (t.hash.length() > 0 && t.name.length() > 0) out.add(t);
            }
        } catch (Throwable t) {
            Music.logw("kg.search", t);
        }
        return out;
    }

    /* ------------------------------------------------------------- playlists */

    List<Music.Playlist> playlists() {
        ArrayList<Music.Playlist> out = new ArrayList<Music.Playlist>();
        if (!loggedIn()) return out;
        try {
            JSONObject body = new JSONObject();
            body.put("userid", String.valueOf(userId));
            body.put("token", token);
            body.put("total_ver", 979);
            body.put("type", 2);
            body.put("page", 1);
            body.put("pagesize", 50);
            TreeMap<String, Object> q = new TreeMap<String, Object>();
            q.put("plat", Integer.valueOf(1));
            q.put("userid", Long.valueOf(userId));
            q.put("token", token);
            JSONObject res = post(BASE, "/v7/get_all_list", q, body,
                    "cloudlist.service.kugou.com");
            JSONObject data = res.optJSONObject("data");
            JSONArray info = data == null ? null : data.optJSONArray("info");
            if (info == null) return out;
            for (int i = 0; i < info.length(); i++) {
                JSONObject it = info.optJSONObject(i);
                if (it == null) continue;
                Music.Playlist p = new Music.Playlist();
                p.name = it.optString("name", "");
                p.gcid = it.optString("global_collection_id", "");
                p.count = it.optInt("count", it.optInt("m_count", 0));
                String pic = it.optString("pic", "");
                p.cover = pic.replace("{size}", "240");
                if (p.gcid.length() > 0) out.add(p);
            }
        } catch (Throwable t) {
            Music.logw("kg.playlists", t);
        }
        return out;
    }

    /**
     * 按歌名/关键词搜歌单：/v1/search/special（complexsearch 路由）。
     * 条目里的 contain 是"命中的歌名"，等于搜的词就说明歌单里真的收录了这首歌。
     */
    List<Music.Playlist> searchPlaylists(String kw, int page) {
        ArrayList<Music.Playlist> out = new ArrayList<Music.Playlist>();
        if (kw == null || kw.trim().length() == 0) return out;
        try {
            TreeMap<String, Object> q = new TreeMap<String, Object>();
            q.put("keyword", kw.trim());
            q.put("page", Integer.valueOf(page));
            q.put("pagesize", Integer.valueOf(36));
            q.put("platform", "AndroidFilter");
            q.put("nocollect", Integer.valueOf(0));
            q.put("iscorrection", Integer.valueOf(1));
            q.put("albumhide", Integer.valueOf(0));
            JSONObject body = get(BASE, "/v1/search/special", q, "complexsearch.kugou.com");
            JSONObject data = body.optJSONObject("data");
            JSONArray items = data == null ? null : data.optJSONArray("info");
            if (items == null && data != null) items = data.optJSONArray("lists");
            if (items == null) return out;
            for (int i = 0; i < items.length(); i++) {
                JSONObject it = items.optJSONObject(i);
                if (it == null) continue;
                Music.Playlist p = new Music.Playlist();
                p.gcid = it.optString("gid", "");
                p.name = it.optString("specialname", "");
                if (p.gcid.length() == 0 || p.name.length() == 0) continue;
                p.cover = it.optString("img", "").replace("{size}", "240");
                p.count = it.optInt("song_count", 0);
                p.author = it.optString("nickname", "");
                p.contain = it.optString("contain", "");
                out.add(p);
            }
        } catch (Throwable t) {
            Music.logw("kg.searchPlaylists", t);
        }
        return out;
    }

    List<Music.Track> tracks(String gcid, int limit) {        ArrayList<Music.Track> out = new ArrayList<Music.Track>();
        try {
            int pageSize = 300;
            int begin = 0;
            int total = -1;
            while (out.size() < limit && begin < 2000) {
                TreeMap<String, Object> q = new TreeMap<String, Object>();
                q.put("area_code", Integer.valueOf(1));
                q.put("begin_idx", Integer.valueOf(begin));
                q.put("plat", Integer.valueOf(1));
                q.put("type", Integer.valueOf(1));
                q.put("mode", Integer.valueOf(1));
                q.put("personal_switch", Integer.valueOf(1));
                q.put("extend_fields", "abtags,hot_cmt,popularization");
                q.put("pagesize", Integer.valueOf(pageSize));
                q.put("global_collection_id", gcid);
                q.put("clientver", Integer.valueOf(11561));
                JSONObject body = get(BASE, "/pubsongs/v2/get_other_list_file_nofilt", q, null);
                JSONObject data = body.optJSONObject("data");
                if (data == null) break;
                if (total < 0) total = data.optInt("count", 0);
                JSONArray songs = data.optJSONArray("songs");
                if (songs == null || songs.length() == 0) break;
                for (int i = 0; i < songs.length(); i++) {
                    Music.Track t = trackFromList(songs.optJSONObject(i));
                    if (t != null) out.add(t);
                }
                begin += pageSize;
                if (total > 0 && begin >= total) break;
            }
        } catch (Throwable t) {
            Music.logw("kg.tracks", t);
        }
        return out;
    }

    private Music.Track trackFromList(JSONObject s) {
        if (s == null) return null;
        Music.Track t = new Music.Track();
        String title = s.optString("name", s.optString("filename", ""));
        String singer = "";
        int dash = title.indexOf(" - ");
        if (dash > 0) {
            singer = title.substring(0, dash);
            title = title.substring(dash + 3);
        }
        JSONObject album = s.optJSONObject("albuminfo");
        JSONObject trans = s.optJSONObject("trans_param");
        t.name = title;
        t.singer = singer.length() > 0 ? singer
                : (album == null ? "" : album.optString("singername", ""));
        t.album = album == null ? "" : album.optString("name", "");
        t.hash = s.optString("hash", "").toUpperCase();
        t.mixSongId = s.optLong("mixsongid", s.optLong("add_mixsongid", 0));
        t.durationSec = s.optInt("timelen", 0) / 1000;
        String cover = trans == null ? "" : trans.optString("union_cover", "");
        if (cover.length() == 0 && trans != null) cover = trans.optString("cover", "");
        t.cover = cover.replace("{size}", "480");
        return (t.hash.length() > 0 && t.name.length() > 0) ? t : null;
    }

    /* --------------------------------------------------------------- play url */

    private String verifyTicket() {
        long now = System.currentTimeMillis();
        if (ticket.length() > 0 && now < ticketExp) return ticket;
        try {
            TreeMap<String, Object> q = new TreeMap<String, Object>();
            q.put("module_id", Integer.valueOf(51));
            JSONObject body = get(BASE, "/v1/user_verify", q, "trackercdngz.kugou.com");
            JSONObject data = body.optJSONObject("data");
            String auth = data == null ? "" : data.optString("auth", "");
            if (auth.length() > 0) {
                ticket = auth;
                ticketExp = now + 600000L;
            }
        } catch (Throwable t) {
            Music.logw("kg.ticket", t);
        }
        return ticket;
    }

    /** POST /v2/get_res_privilege/lite -- one call returns the rights of every quality tier */
    private JSONObject privilege(String hash, long albumId) {
        String key = hash.toLowerCase() + "|" + albumId;
        Long exp = privExp.get(key);
        JSONObject hit = privCache.get(key);
        if (hit != null && exp != null && exp.longValue() > System.currentTimeMillis()) return hit;
        try {
            JSONArray resource = new JSONArray();
            JSONObject r = new JSONObject();
            r.put("type", "audio");
            r.put("page_id", 0);
            r.put("hash", hash.toLowerCase());
            r.put("album_id", albumId);
            resource.put(r);

            JSONArray qualities = new JSONArray();
            String[] tiers = { "128", "320", "flac", "high", "viper_atmos", "viper_tape",
                    "viper_clear", "super", "multitrack" };
            for (int i = 0; i < tiers.length; i++) qualities.put(tiers[i]);

            JSONObject body = new JSONObject();
            body.put("appid", appid);
            body.put("area_code", 1);
            body.put("behavior", "play");
            body.put("clientver", clientver);
            body.put("need_hash_offset", 1);
            body.put("relate", 1);
            body.put("support_verify", 1);
            body.put("resource", resource);
            body.put("qualities", qualities);

            JSONObject res = post(BASE, "/v2/get_res_privilege/lite", null, body,
                    "media.store.kugou.com");
            JSONArray data = res.optJSONArray("data");
            JSONObject item = (data != null && data.length() > 0) ? data.optJSONObject(0) : null;
            if (item != null) {
                privCache.put(key, item);
                privExp.put(key, Long.valueOf(System.currentTimeMillis() + 900000L));
            }
            return item;
        } catch (Throwable t) {
            Music.logw("kg.privilege", t);
            return null;
        }
    }

    /**
     * Pick the best playable tier. Same rules as _best_source: skip paid tiers unless this is
     * the concept build's free 128k, skip status==0 unless free-128, and prefer the ogg hash.
     */
    private String[] bestSource(JSONObject item, String wanted) {
        if (item == null) return null;
        JSONArray goods = item.optJSONArray("relate_goods");
        JSONObject trans = item.optJSONObject("trans_param");
        String[] order = { "super", "viper_atmos", "viper_tape", "viper_clear", "high", "flac",
                "320", "128" };
        int start = order.length - 1;
        for (int i = 0; i < order.length; i++) {
            if (order[i].equals(wanted)) { start = i; break; }
        }
        for (int i = start; i < order.length; i++) {
            String quality = order[i];
            JSONObject entry = null;
            if (goods != null) {
                for (int k = 0; k < goods.length(); k++) {
                    JSONObject g = goods.optJSONObject(k);
                    if (g != null && quality.equals(g.optString("quality", ""))) { entry = g; break; }
                }
            }
            if (entry == null) continue;
            int privilege = entry.optInt("privilege", 0);
            boolean privileged = privilege != 0;
            if (!privileged && entry.optInt("pay_type", 0) != 0) privileged = true;
            boolean freeListen = lite && "128".equals(quality) && privileged;
            if (privileged && !freeListen) continue;
            if (entry.optInt("status", 1) == 0 && !freeListen) continue;
            String ogg = trans == null ? "" : trans.optString("ogg_" + quality + "_hash", "");
            String hash = ogg.length() > 0 ? ogg : entry.optString("hash", "");
            if (hash.length() == 0) hash = item.optString("hash", "");
            if (hash.length() > 0) return new String[] { quality, hash };
        }
        return null;
    }

    Music.Api.Play play(Music.Track t, String quality) {
        Music.Api.Play out = new Music.Api.Play();
        if (t == null || t.hash == null || t.hash.length() == 0) return out;
        if (!loggedIn()) {
            out.quality = "nologin";
            return out;
        }
        String cacheKey = t.hash.toLowerCase() + "|" + quality + "|" + t.mixSongId;
        Long exp = urlExp.get(cacheKey);
        String[] cached = urlCache.get(cacheKey);
        if (cached != null && exp != null && exp.longValue() > System.currentTimeMillis()) {
            out.url = cached[0];
            out.quality = cached[1];
            return out;
        }

        String ticketNow = verifyTicket();
        if (ticketNow.length() == 0) {
            out.quality = "noticket";
            return out;
        }

        String playQuality = "128";
        String playHash = t.hash.toLowerCase();
        if (!"128".equals(quality)) {
            JSONObject item = privilege(t.hash, 0);
            String[] picked = bestSource(item, quality == null ? "320" : quality);
            if (picked != null) {
                playQuality = picked[0];
                playHash = picked[1];
            } else {
                playQuality = quality;
            }
        }

        try {
            /* the ticket has to be exchanged for auth/open_time first, tracker returns status 2 otherwise */
            TreeMap<String, Object> aq = new TreeMap<String, Object>();
            aq.put("authorization", ticketNow);
            aq.put("module_id", Integer.valueOf(51));
            aq.put("album_audio_id", Long.valueOf(t.mixSongId));
            aq.put("clientver", Integer.valueOf(11561));
            aq.put("hash", playHash);
            JSONObject authz = get("http://gateway.kugou.com", "/v1/authorization", aq,
                    "trackercdngz.kugou.com");
            JSONObject inner = authz.optJSONObject("data");
            String auth = inner == null ? "" : inner.optString("auth", "");
            long openTime = inner == null ? 0 : inner.optLong("open_time", 0);
            if (auth.length() == 0 && openTime == 0) {
                out.quality = "noauth";
                return out;
            }

            TreeMap<String, Object> q = new TreeMap<String, Object>();
            q.put("album_id", Integer.valueOf(0));
            q.put("area_code", Integer.valueOf(1));
            q.put("module", "");
            q.put("hash", playHash);
            q.put("need_m", Integer.valueOf(0));
            q.put("ssa_flag", "is_fromtrack");
            q.put("version", Integer.valueOf(11430));
            q.put("open_time", Long.valueOf(openTime));
            q.put("ptype", Integer.valueOf(0));
            q.put("need_ogg", Integer.valueOf(1));
            q.put("page_id", Integer.valueOf(967177915));
            q.put("auth", auth);
            q.put("mtype", Integer.valueOf(0));
            q.put("quality", playQuality);
            q.put("album_audio_id", Long.valueOf(t.mixSongId));
            q.put("behavior", "play");
            q.put("pid", Integer.valueOf(411));
            q.put("module_id", Integer.valueOf(51));
            q.put("cmd", Integer.valueOf(26));
            q.put("ppage_id", "356753938,823673182,967485191");
            q.put("clientver", Integer.valueOf(11561));
            q.put("pidversion", Integer.valueOf(3001));
            q.put("cdnBackup", Integer.valueOf(1));

            JSONObject body = request(BASE, "/tracker/v5/url", "GET", q, null, null,
                    SIGN_ANDROID, true);
            String url = pickUrl(body);
            if (url.length() > 0) {
                out.url = url;
                out.quality = playQuality;
                urlCache.put(cacheKey, new String[] { url, playQuality });
                urlExp.put(cacheKey, Long.valueOf(System.currentTimeMillis() + 300000L));
            } else {
                out.quality = "nourl";
            }
        } catch (Throwable e) {
            Music.logw("kg.play", e);
        }
        return out;
    }

    /** url / play_url / backup_url at top level, then inside data / info */
    private String pickUrl(JSONObject body) {
        if (body == null) return "";
        String[] keys = { "url", "play_url", "playUrl", "backup_url", "backupUrl", "backupUrls" };
        for (int i = 0; i < keys.length; i++) {
            String u = firstString(body.opt(keys[i]));
            if (u.length() > 0) return u;
        }
        JSONObject data = body.optJSONObject("data");
        if (data != null) {
            String u = pickUrl(data);
            if (u.length() > 0) return u;
        }
        JSONObject info = body.optJSONObject("info");
        if (info != null) {
            String u = pickUrl(info);
            if (u.length() > 0) return u;
        }
        return "";
    }

    private String firstString(Object v) {
        if (v == null || v == JSONObject.NULL) return "";
        if (v instanceof String) return ((String) v).trim();
        if (v instanceof JSONArray) {
            JSONArray a = (JSONArray) v;
            for (int i = 0; i < a.length(); i++) {
                String s = firstString(a.opt(i));
                if (s.length() > 0) return s;
            }
        }
        return "";
    }

    /* ----------------------------------------------------------------- lyric */

    Music.Lrc lyric(Music.Track t) {
        if (t == null || t.hash == null || t.hash.length() == 0) return Music.Lrc.EMPTY;
        try {
            TreeMap<String, Object> q = new TreeMap<String, Object>();
            q.put("album_audio_id", Integer.valueOf(0));
            q.put("appid", Integer.valueOf(appid));
            q.put("clientver", Integer.valueOf(clientver));
            q.put("duration", Integer.valueOf(t.durationSec * 1000));
            q.put("hash", t.hash.toLowerCase());
            q.put("keyword", "");
            q.put("lrctxt", Integer.valueOf(1));
            q.put("man", "no");
            /* lyrics.kugou.com: 搜索是"裸参数 + android 签名"（不要身份块），
             * /download 则是普通带身份的请求——两边都是 android 签名，不是 web */
            JSONObject search = request(BASE_LYRIC, "/v1/search", "GET", q, null, null,
                    SIGN_ANDROID, false, true);
            JSONArray cands = search.optJSONArray("candidates");
            if (cands == null || cands.length() == 0) return Music.Lrc.EMPTY;
            JSONObject c = cands.optJSONObject(0);
            if (c == null) return Music.Lrc.EMPTY;

            TreeMap<String, Object> dq = new TreeMap<String, Object>();
            dq.put("ver", Integer.valueOf(1));
            dq.put("client", "android");
            dq.put("id", String.valueOf(c.optLong("id", 0)));
            dq.put("accesskey", c.optString("accesskey", ""));
            dq.put("fmt", "krc");
            dq.put("charset", "utf8");
            JSONObject dl = request(BASE_LYRIC, "/download", "GET", dq, null, null,
                    SIGN_ANDROID, false);
            String content = dl.optString("content", "");
            if (content.length() == 0) return Music.Lrc.EMPTY;
            String text = KgLrc.decodePayload(content, dl.optString("contenttype", "0"));
            return Music.Lrc.parse(KgLrc.krcToLrc(text));
        } catch (Throwable e) {
            Music.logw("kg.lyric", e);
            return Music.Lrc.EMPTY;
        }
    }

    /* ------------------------------------------------------- daily check-in */

    static final class Vip {
        boolean ok;              /* 上游认了这一次上报 */
        boolean already;         /* 今天已经领过（130012/130022/130018/30002） */
        boolean riskControl;     /* 20028 = 腾讯滑块验证，端上过不去 */
        int errorCode;
        String note = "";
    }

    /**
     * T9-29: 每日签到上报。官方概念版在本地计时 3 分钟才发这个请求，但服务端只认
     * {"mixsongid"} 与"今天是否已发"——所以时长不需要真的等（见 python 侧第八章结论）。
     */
    Vip reportListen(long mixSongId) {
        Vip out = new Vip();
        try {
            JSONObject body = new JSONObject();
            body.put("mixsongid", mixSongId);
            JSONObject res = request("https://youth.kugou.com", "/v2/report/listen_song",
                    "POST", null, body.toString(), null, SIGN_ANDROID, false);
            out.errorCode = res.optInt("error_code", res.optInt("err_code", 0));
            int status = res.optInt("status", 0);
            int code = out.errorCode != 0 ? out.errorCode : status;
            if (code == 130012 || code == 130022 || code == 130018 || code == 30002) {
                out.already = true;
                out.ok = true;
                out.note = "今天已经领过了";
            } else if (code == 20028) {
                out.riskControl = true;
                out.note = "被风控（需要滑块验证）";
            } else if (status == 1 || code == 0) {
                out.ok = true;
                out.note = "上报成功";
            } else {
                out.note = "上游返回 " + code;
            }
        } catch (Throwable t) {
            Music.logw("kg.reportListen", t);
            out.note = "网络失败";
        }
        return out;
    }

    /** 本月领取记录里有没有今天这一条 */
    boolean claimedToday() {
        try {
            TreeMap<String, Object> q = new TreeMap<String, Object>();
            q.put("latest_limit", Integer.valueOf(100));
            JSONObject body = get("https://youth.kugou.com",
                    "/youth/v1/activity/get_month_vip_record", q, null);
            JSONObject data = body.optJSONObject("data");
            JSONArray list = data == null ? null : data.optJSONArray("list");
            if (list == null) return false;
            String today = todayString();
            for (int i = 0; i < list.length(); i++) {
                JSONObject it = list.optJSONObject(i);
                if (it != null && today.equals(it.optString("day", ""))) return true;
            }
        } catch (Throwable t) {
            Music.logw("kg.claimedToday", t);
        }
        return false;
    }

    /** 上报用的 mixsongid：先用上次播的那首，没有再退到「我喜欢」第一首 */
    long pickMixSongId(Context c) {
        long saved = Music.prefs(c).getLong("last_mixsongid", 0);
        if (saved > 0) return saved;
        try {
            List<Music.Playlist> pls = playlists();
            Music.Playlist fav = null;
            for (int i = 0; i < pls.size(); i++) {
                if ("我喜欢".equals(pls.get(i).name)) { fav = pls.get(i); break; }
            }
            if (fav == null) {
                for (int i = 0; i < pls.size(); i++) {
                    if (pls.get(i).count > 0) { fav = pls.get(i); break; }
                }
            }
            if (fav == null) return 0;
            List<Music.Track> tracks = tracks(fav.gcid, 30);
            for (int i = 0; i < tracks.size(); i++) {
                if (tracks.get(i).mixSongId > 0) return tracks.get(i).mixSongId;
            }
        } catch (Throwable t) {
            Music.logw("kg.pickMixSongId", t);
        }
        return 0;
    }

    static String todayString() {
        java.text.SimpleDateFormat f = new java.text.SimpleDateFormat("yyyy-MM-dd");
        return f.format(new java.util.Date());
    }

    /* ---------------------------------------------------------------- helpers */

    private static long parseLong(String s, long dflt) {
        try { return Long.parseLong(s.trim()); } catch (Throwable t) { return dflt; }
    }

    static String readAll(InputStream in) throws Exception {
        if (in == null) return "";
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        byte[] buf = new byte[8192];
        int n;
        while ((n = in.read(buf)) > 0) bos.write(buf, 0, n);
        return new String(bos.toByteArray(), "UTF-8");
    }

    /** percent-encode like python's urllib.parse.quote (space -> %20, keeps -_.~) */
    static String enc(String s) {
        if (s == null) return "";
        try {
            byte[] raw = s.getBytes("UTF-8");
            StringBuilder sb = new StringBuilder(raw.length * 3);
            for (int i = 0; i < raw.length; i++) {
                int b = raw[i] & 0xFF;
                boolean safe = (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z')
                        || (b >= '0' && b <= '9') || b == '-' || b == '_' || b == '.'
                        || b == '~' || b == '/';           /* python quote() keeps '/' */
                if (safe) sb.append((char) b);
                else {
                    sb.append('%');
                    sb.append(Character.toUpperCase(Character.forDigit((b >> 4) & 0xF, 16)));
                    sb.append(Character.toUpperCase(Character.forDigit(b & 0xF, 16)));
                }
            }
            return sb.toString();
        } catch (Throwable t) {
            return "";
        }
    }

    static String b64(byte[] raw) {
        return Base64.encodeToString(raw, Base64.NO_WRAP);
    }
}
