/*
 * KgRsa.java -- T9-27: the "p" parameter of /v3/get_my_info.
 *
 * KuGou encrypts {token, clienttime} with RSA *raw* (no padding: the payload is left-zero
 * padded to the modulus length, then modpow). javax.crypto cannot do that, so the modulus
 * and exponent are pulled out of the X.509 SubjectPublicKeyInfo with KeyFactory and the
 * modular exponentiation is done on BigInteger directly.
 */
package com.tgz02.voice;

import android.util.Base64;

import java.math.BigInteger;
import java.security.KeyFactory;
import java.security.PublicKey;
import java.security.interfaces.RSAPublicKey;
import java.security.spec.X509EncodedKeySpec;

final class KgRsa {

    private KgRsa() { }

    /* same two keys as kg/crypto.py (standard = appid 1005, lite = 3116) */
    private static final String KEY_STANDARD =
            "MIGfMA0GCSqGSIb3DQEBAQUAA4GNADCBiQKBgQDIAG7QOELSYoIJvTFJhMpe1s/gbjDJX51HBNnEl5H"
          + "XqTW6lQ7LC8jr9fWZTwusknp+sVGzwd40MwP6U5yDE27M/X1+UR4tvOGOqp94TJtQ1EPnWGWXngpeIW5"
          + "GxoQGao1rmYWAu6oi1z9XkChrsUdC6DJE5E221wf/4WLFxwAtRQIDAQAB";

    private static final String KEY_LITE =
            "MIGfMA0GCSqGSIb3DQEBAQUAA4GNADCBiQKBgQDECi0Np2UR87scwrvTr72L6oO01rBbbBPriSDFPxr3"
          + "Z5syug0O24QyQO8bg27+0+4kBzTBTBOZ/WWU0WryL1JSXRTXLgFVxtzIY41Pe7lPOgsfTCn5kZcvKhYK"
          + "JesKnnJDNr5/abvTGf+rHG3YRwsCHcQ08/q6ifSioBszvb3QiwIDAQAB";

    /**
     * raw-modpow encrypt -> lower-case hex, zero padded to the modulus width.
     * The caller upper-cases it (python does .upper() at the call site).
     */
    static String rawEncrypt(String payload, boolean lite) {
        try {
            RSAPublicKey key = load(lite ? KEY_LITE : KEY_STANDARD);
            BigInteger n = key.getModulus();
            BigInteger e = key.getPublicExponent();
            int keyLen = (n.bitLength() + 7) / 8;
            byte[] data = payload.getBytes("UTF-8");
            if (data.length > keyLen) return "";
            byte[] block = new byte[keyLen];
            System.arraycopy(data, 0, block, keyLen - data.length, data.length);
            BigInteger m = new BigInteger(1, block);
            String hex = m.modPow(e, n).toString(16);
            while (hex.length() < keyLen * 2) hex = "0" + hex;
            return hex;
        } catch (Throwable t) {
            Music.logw("rsa", t);
            return "";
        }
    }

    private static RSAPublicKey load(String b64) throws Exception {
        byte[] der = Base64.decode(b64, Base64.DEFAULT);
        PublicKey k = KeyFactory.getInstance("RSA").generatePublic(new X509EncodedKeySpec(der));
        return (RSAPublicKey) k;
    }
}
