/*
 * KgLrc.java -- T9-27: KRC lyric decoding (port of kg/lyrics.py).
 *
 * The /download endpoint returns base64 of: 4-byte header + XOR'd zlib stream. When the
 * payload is not KRC it is plain base64 LRC. Both paths end in a normalised LRC with
 * [mm:ss.xx] stamps, which is what Music.Lrc parses.
 */
package com.tgz02.voice;

import android.util.Base64;

import java.io.ByteArrayOutputStream;
import java.util.zip.Inflater;

final class KgLrc {

    private KgLrc() { }

    private static final byte[] XOR_KEY = {
            64, 71, 97, 119, 94, 50, 116, 71, 81, 54, 49, 45, (byte) 206, (byte) 210, 110, 105 };

    /** contenttype 0 (or missing) means KRC; anything else is base64 LRC */
    static String decodePayload(String contentB64, String contentType) {
        if (contentB64 == null || contentB64.length() == 0) return "";
        boolean krc = contentType == null || contentType.length() == 0 || "0".equals(contentType);
        if (krc) {
            String text = decodeKrc(contentB64);
            if (text != null && text.length() > 0) return text;
        }
        return plain(contentB64);
    }

    private static String decodeKrc(String b64) {
        try {
            byte[] raw = Base64.decode(b64, Base64.DEFAULT);
            if (raw.length <= 4) return "";
            byte[] body = new byte[raw.length - 4];
            for (int i = 0; i < body.length; i++) {
                body[i] = (byte) (raw[i + 4] ^ XOR_KEY[i % XOR_KEY.length]);
            }
            Inflater inf = new Inflater();
            inf.setInput(body);
            ByteArrayOutputStream out = new ByteArrayOutputStream(body.length * 4);
            byte[] buf = new byte[8192];
            while (!inf.finished()) {
                int n = inf.inflate(buf);
                if (n <= 0) break;
                out.write(buf, 0, n);
            }
            inf.end();
            return new String(out.toByteArray(), "UTF-8");
        } catch (Throwable t) {
            return "";
        }
    }

    private static String plain(String b64) {
        try {
            return new String(Base64.decode(b64, Base64.DEFAULT), "UTF-8");
        } catch (Throwable t) {
            return "";
        }
    }

    /**
     * KRC line: [1234,567](0,200,0)<0,630,0>字...
     *           -> [00:01.23]字
     * Line-level metadata (no comma in the stamp) is dropped, word timing tags stripped.
     */
    static String krcToLrc(String text) {
        if (text == null) return "";
        StringBuilder out = new StringBuilder();
        String[] lines = text.split("\n");
        for (int i = 0; i < lines.length; i++) {
            String line = lines[i];
            if (line.length() < 3 || line.charAt(0) != '[') continue;
            int close = line.indexOf(']');
            if (close < 0) continue;
            String head = line.substring(1, close);
            int comma = head.indexOf(',');
            if (comma < 0) continue;
            long ms;
            try {
                ms = Long.parseLong(head.substring(0, comma).trim());
            } catch (Throwable t) {
                continue;
            }
            String body = line.substring(close + 1);
            while (body.length() > 0 && body.charAt(0) == '(') {
                int end = body.indexOf(')');
                if (end < 0) break;
                body = body.substring(end + 1);
            }
            body = body.replaceAll("<[^>]*>", "");
            long min = ms / 60000;
            long rem = ms % 60000;
            String stamp = "[" + two(min) + ":" + two(rem / 1000) + "."
                    + two((rem % 1000) / 10) + "]";
            out.append(stamp).append(body).append('\n');
        }
        return out.toString();
    }

    private static String two(long v) {
        return v < 10 ? "0" + v : String.valueOf(v);
    }
}
