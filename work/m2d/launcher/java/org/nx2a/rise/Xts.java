package org.nx2a.rise;

import javax.crypto.Cipher;
import javax.crypto.spec.SecretKeySpec;

/** Plain Java (no Android): checked on the PC against a reference (work/m2d/launcher/test/xts_check.py) */
final class Xts {
    /** AES-128-XTS decryption of whole 0x200-byte sectors from sector 0, the tweak the sector number in big-endian (Nintendo's) */
    static byte[] decrypt(byte[] key, byte[] in) {
        try {
            Cipher d = Cipher.getInstance("AES/ECB/NoPadding"), t = Cipher.getInstance("AES/ECB/NoPadding");
            d.init(Cipher.DECRYPT_MODE, new SecretKeySpec(key, 0, 16, "AES")); t.init(Cipher.ENCRYPT_MODE, new SecretKeySpec(key, 16, 16, "AES"));
            byte[] out = new byte[in.length], tw = new byte[16], x = new byte[16];
            for (int s = 0; s < in.length / 0x200; s++) {
                byte[] sec = new byte[16]; for (int i = 0; i < 8; i++) sec[15 - i] = (byte) ((long) s >>> (8 * i));
                tw = t.doFinal(sec);
                for (int j = 0; j < 0x200; j += 16) {
                    int o = s * 0x200 + j;
                    for (int i = 0; i < 16; i++) x[i] = (byte) (in[o + i] ^ tw[i]);
                    byte[] y = d.doFinal(x);
                    for (int i = 0; i < 16; i++) out[o + i] = (byte) (y[i] ^ tw[i]);
                    int carry = 0; for (int i = 0; i < 16; i++) { int v = (tw[i] & 0xff) << 1 | carry; carry = v >>> 8; tw[i] = (byte) v; }
                    if (carry != 0) tw[0] ^= (byte) 0x87;
                }
            }
            return out;
        } catch (Exception e) { return null; }
    }
}
