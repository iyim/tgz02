/*
 * KgSign.java -- T9-27: KuGou request signing, ported from kg/sign.py.
 *
 * This is the piece that made the player depend on the operator's PC: the LAN python
 * service signed every request (md5 over sorted params + a per-platform salt). Signing here
 * means the device can talk to gateway.kugou.com itself.
 *
 * Rules replicated exactly (any deviation = status != 1 from the gateway):
 *   android : md5(salt + "k1=v1k2=v2..." + body + salt), k sorted ascending
 *   web     : same but with the web salt, used by login-user.kugou.com
 *   key     : md5(hash + keySalt + appid + mid + userid)
 */
package com.tgz02.voice;

import org.json.JSONArray;
import org.json.JSONObject;

import java.math.BigInteger;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Iterator;
import java.util.List;
import java.util.TreeMap;
import java.util.UUID;

final class KgSign {

    private KgSign() { }

    /* platform constants -- mirror kg/sign.py CONFIG */
    static final int LITE_APPID = 3116;
    static final int LITE_CLIENTVER = 11440;
    static final int APPID = 1005;
    static final int CLIENTVER = 20489;
    static final int SRCAPPID = 2919;

    private static final String SALT_WEB = "NVPh5oo715z5DIWAeQlhMDsWXXQV4hwt";
    private static final String SALT_ANDROID = "OIlwieks28dk2k092lksi2UIkp";
    private static final String SALT_ANDROID_LITE = "LnT6xpN3khm36zse0QzvmgTZ3waWdRSA";
    private static final String SALT_SIGN_KEY = "57ae12eb6890223e355ccfcb74edf70d";
    private static final String SALT_SIGN_KEY_LITE = "185672dd44712f60bb1736df5a377e82";

    static String md5(String s) {
        try {
            MessageDigest md = MessageDigest.getInstance("MD5");
            return hex(md.digest(s.getBytes("UTF-8")));
        } catch (Throwable t) {
            return "";
        }
    }

    /** md5(salt + params + body + salt) with the raw body bytes appended (POST json) */
    static String signatureAndroid(TreeMap<String, Object> params, byte[] body, boolean lite) {
        String salt = lite ? SALT_ANDROID_LITE : SALT_ANDROID;
        String flat = flatten(params);
        try {
            MessageDigest md = MessageDigest.getInstance("MD5");
            md.update(salt.getBytes("UTF-8"));
            md.update(flat.getBytes("UTF-8"));
            if (body != null && body.length > 0) md.update(body);
            md.update(salt.getBytes("UTF-8"));
            return hex(md.digest());
        } catch (Throwable t) {
            return "";
        }
    }

    static String signatureWeb(TreeMap<String, Object> params, String body) {
        return md5(SALT_WEB + flatten(params) + (body == null ? "" : body) + SALT_WEB);
    }

    /** the tracker needs "key": md5(hash + salt + appid + mid + userid) */
    static String signKey(String songHash, String mid, long userId, int appid, boolean lite) {
        String salt = lite ? SALT_SIGN_KEY_LITE : SALT_SIGN_KEY;
        return md5((songHash == null ? "" : songHash) + salt + appid
                + (mid == null ? "" : mid) + (userId == 0 ? 0 : userId));
    }

    /** "k1=v1k2=v2" over the keys sorted ascending, values stringified like python */
    static String flatten(TreeMap<String, Object> params) {
        StringBuilder sb = new StringBuilder();
        for (String k : params.keySet()) {
            sb.append(k).append('=').append(stringify(params.get(k)));
        }
        return sb.toString();
    }

    static String stringify(Object v) {
        if (v == null) return "";
        if (v instanceof String) return (String) v;
        if (v instanceof Boolean) return ((Boolean) v).booleanValue() ? "true" : "false";
        if (v instanceof JSONObject) return ((JSONObject) v).toString();
        if (v instanceof JSONArray) return ((JSONArray) v).toString();
        if (v instanceof Number) {
            if (v instanceof Double || v instanceof Float) {
                double d = ((Number) v).doubleValue();
                if (d == Math.rint(d)) return String.valueOf((long) d);
            }
            return String.valueOf(v);
        }
        return String.valueOf(v);
    }

    /** guid -> md5 hex read as a base-16 integer, rendered decimal (the "mid" param) */
    static String calculateMid(String guid) {
        try {
            return new BigInteger(md5(guid), 16).toString();
        } catch (Throwable t) {
            return "0";
        }
    }

    static String newGuid() {
        return UUID.randomUUID().toString();
    }

    private static String hex(byte[] d) {
        StringBuilder sb = new StringBuilder(d.length * 2);
        for (int i = 0; i < d.length; i++) {
            int b = d[i] & 0xFF;
            if (b < 16) sb.append('0');
            sb.append(Integer.toHexString(b));
        }
        return sb.toString();
    }

    /* helpers used by KgClient when it has to build a param map in order */
    static TreeMap<String, Object> map() {
        return new TreeMap<String, Object>();
    }

    static List<String> keys(TreeMap<String, Object> m) {
        return new ArrayList<String>(m.keySet());
    }

    static String sortedJoin(List<String> list) {
        ArrayList<String> copy = new ArrayList<String>(list);
        Collections.sort(copy);
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < copy.size(); i++) sb.append(copy.get(i));
        return sb.toString();
    }

    static String opt(JSONObject o, String k, String dflt) {
        if (o == null) return dflt;
        String v = o.optString(k, dflt);
        return v == null ? dflt : v;
    }

    /** iterate a JSONObject's keys (org.json has keys() but it is awkward to type in Java 8) */
    static List<String> names(JSONObject o) {
        ArrayList<String> out = new ArrayList<String>();
        if (o == null) return out;
        Iterator<String> it = o.keys();
        while (it.hasNext()) out.add(it.next());
        return out;
    }
}
