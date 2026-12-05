package org.nx2a.rise;

import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Typeface;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES30;
import android.util.Log;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** The launcher's look, made from the player's own copy of the game (RomFS, read through the native pak reader) and kept in the app's files folder:
 *  nothing of the game is in the APK. Fonts: RE Engine .oft = "FBFO" + the OpenType file XOR'd with a key of its length. Textures: RE Engine TEX 28
 *  (Switch block-linear, BC1 / BC7 / ASTC), decoded by the GPU's own decoder (GLES) and saved as PNG. */
final class GameAssets {
    static final String TAG = "nx2a-launcher";
    static final int VERSION = 2;   // the cache's layout: a new one builds it again
    static final String GUI = "natives/nsw/gui/";
    final File dir;
    Bitmap keyart, logo, frame, common;
    Typeface title;

    GameAssets(File filesDir) { dir = new File(filesDir, "launcher"); }

    boolean cached() { return new File(dir, "stamp-" + VERSION).isFile(); }

    /** The cache, as far as it is there (each piece may be missing: the view falls back to its own drawing). */
    void load() {
        keyart = bmp("keyart.png"); logo = bmp("logo.png"); frame = bmp("frame.png"); common = bmp("common.png");
        title = font("title.otf");
    }
    private Bitmap bmp(String n) { File f = new File(dir, n); return f.isFile() ? BitmapFactory.decodeFile(f.getPath()) : null; }
    private Typeface font(String n) { File f = new File(dir, n); try { return f.isFile() ? Typeface.createFromFile(f) : null; } catch (RuntimeException e) { return null; } }

    /** From the game's archives into the cache; on a thread of its own (a few hundred ms). → whether the main pieces came out */
    boolean build() {
        if (!dir.isDirectory() && !dir.mkdirs()) return false;
        File[] old = dir.listFiles(); if (old != null) for (File f : old) f.delete();   // an older cache's pieces go
        int ok = 0;
        ok += oft(GUI + "01_common/font/cap-skiplatin-b.oft.1", "title.otf");
        ok += tex(new String[]{GUI + "02_title/init/splash_mr_im.tex.28", GUI + "02_title/init/splash_im.tex.28"}, "keyart.png", null);
        ok += tex(new String[]{GUI + "80_texture/logo190319_mr_iam.tex.28", GUI + "80_texture/logo190319_iam.tex.28"}, "logo.png", null);
        ok += tex(new String[]{GUI + "80_texture/message_window_mr_iam.tex.28", GUI + "80_texture/message_window_iam.tex.28"}, "frame.png", null);
        ok += tex(new String[]{GUI + "80_texture/common_iam.tex.28"}, "common.png", null);   // buttons, the gold diamond frame
        Log.i(TAG, "assets from the game: " + ok + " of 5");
        if (ok == 5) try { new FileOutputStream(new File(dir, "stamp-" + VERSION)).close(); } catch (IOException e) { return false; }
        return ok == 5;
    }

    private int oft(String path, String out) {
        byte[] d = LauncherActivity.nativePakFile(path);
        if (d == null || d.length < 8 || d[0] != 'F' || d[1] != 'B' || d[2] != 'F' || d[3] != 'O') return 0;
        int n = d.length - 4, s = n & 0x3f; long seed = 1, delta = 0xAE6E39B58A355F45L;
        for (int i = 0; i < s; i++) seed = 2 * seed + 1;
        long key = s == 0 ? delta : (delta >>> s) | ((seed & delta) << (64 - s));
        byte[] o = new byte[n];
        for (int i = 0; i < n; i++) o[i] = (byte) (d[4 + i] ^ (key >>> (8 * (i & 7))));
        return write(out, o) ? 1 : 0;
    }

    private int tex(String[] paths, String out, int[] crop) {
        for (String p : paths) {
            byte[] d = LauncherActivity.nativePakFile(p); if (d == null) continue;
            Bitmap b = decodeTex(d); if (b == null) { Log.w(TAG, p + ": not decoded"); continue; }
            if (crop != null) b = Bitmap.createBitmap(b, crop[0], crop[1], crop[2], crop[3]);
            try (FileOutputStream f = new FileOutputStream(new File(dir, out))) { b.compress(Bitmap.CompressFormat.PNG, 100, f); return 1; }
            catch (IOException e) { return 0; }
        }
        return 0;
    }
    private boolean write(String out, byte[] b) { try (FileOutputStream f = new FileOutputStream(new File(dir, out))) { f.write(b); return true; } catch (IOException e) { return false; } }

    // ---- TEX 28: 'TEX\0', u32 28, u16 width, height, depth, u16 counts (mips << 12 | images), u32 format, i32 swizzled (1), u32 cube, 4 bytes, then (swizzled)
    // u8 block height log2 | depth << 4, u8 width, u16 0, u16 7, u16 1, then per mip {u64 offset in the file, u32 stored size, u32 size}. Mip 0 only ----
    static Bitmap decodeTex(byte[] d) {
        ByteBuffer b = ByteBuffer.wrap(d).order(ByteOrder.LITTLE_ENDIAN);
        if (d.length < 56 || b.getInt(0) != 0x00584554 || b.getInt(4) != 28) return null;
        int w = b.getShort(8) & 0xffff, h = b.getShort(10) & 0xffff, fmt = b.getInt(16), swz = b.getInt(20), bh = 1 << (d[32] & 15);
        long off = b.getLong(40); int stored = b.getInt(48);
        int[] f = format(fmt); if (f == null || off < 0 || off >= d.length) return null;
        int bx = f[0], by = f[1], bpb = f[2], wb = (w + bx - 1) / bx, hb = (h + by - 1) / by;
        byte[] lin = new byte[wb * hb * bpb];
        if (swz == 1) deswizzle(d, (int) off, Math.min(stored, d.length - (int) off), lin, wb, hb, bpb, bh);
        else System.arraycopy(d, (int) off, lin, 0, Math.min(lin.length, d.length - (int) off));
        return gpuDecode(f[3], w, h, lin);
    }
    /** {block width, block height, bytes a block, GL format (UNORM even for the sRGB ones: the bytes come out as stored)} */
    static int[] format(int fmt) {
        switch (fmt) {
            case 0x47: case 0x48: return new int[]{4, 4, 8, 0x83F1};     // BC1
            case 0x4d: case 0x4e: return new int[]{4, 4, 16, 0x83F3};    // BC3
            case 0x62: case 0x63: return new int[]{4, 4, 16, 0x8E8C};    // BC7
            case 0x402: case 0x403: return new int[]{4, 4, 16, 0x93B0};  // ASTC 4x4
            case 0x40e: case 0x40f: return new int[]{6, 6, 16, 0x93B4};  // ASTC 6x6
            case 0x417: case 0x418: return new int[]{8, 8, 16, 0x93B7};  // ASTC 8x8
            default: return null;
        }
    }
    /** Tegra X1 block-linear (GOBs of 64 bytes x 8 rows, bh GOBs a block) → rows of blocks */
    static void deswizzle(byte[] src, int base, int n, byte[] dst, int wb, int hb, int bpb, int bh) {
        int rowb = wb * bpb, gx = (rowb + 63) / 64;
        for (int y = 0; y < hb; y++) for (int xb = 0; xb < wb; xb++) {
            int x = xb * bpb;
            int a = (y / (8 * bh)) * gx * 512 * bh + (x / 64) * 512 * bh + ((y % (8 * bh)) / 8) * 512 + ((x % 64) / 32) * 256 + ((y % 8) / 2) * 64 + ((x % 32) / 16) * 32 + (y % 2) * 16 + (x % 16);
            if (a + bpb <= n) System.arraycopy(src, base + a, dst, y * rowb + x, bpb);
        }
    }

    /** The compressed blocks through the GPU's texture unit into an RGBA8 target, read back premultiplied (a Bitmap's own form) */
    static Bitmap gpuDecode(int glFmt, int w, int h, byte[] blocks) {
        EGLDisplay dpy = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY); int[] v = new int[2];
        if (dpy == EGL14.EGL_NO_DISPLAY || !EGL14.eglInitialize(dpy, v, 0, v, 1)) return null;
        EGLConfig[] cfg = new EGLConfig[1]; int[] n = new int[1];
        int[] attr = {EGL14.EGL_RENDERABLE_TYPE, 0x40 /* EGL_OPENGL_ES3_BIT */, EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT, EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8, EGL14.EGL_ALPHA_SIZE, 8, EGL14.EGL_NONE};
        if (!EGL14.eglChooseConfig(dpy, attr, 0, cfg, 0, 1, n, 0) || n[0] < 1) return null;
        EGLContext ctx = EGL14.eglCreateContext(dpy, cfg[0], EGL14.EGL_NO_CONTEXT, new int[]{EGL14.EGL_CONTEXT_CLIENT_VERSION, 3, EGL14.EGL_NONE}, 0);
        EGLSurface surf = EGL14.eglCreatePbufferSurface(dpy, cfg[0], new int[]{EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE}, 0);
        Bitmap out = null;
        if (ctx != EGL14.EGL_NO_CONTEXT && surf != EGL14.EGL_NO_SURFACE && EGL14.eglMakeCurrent(dpy, surf, surf, ctx)) {
            int[] t = new int[2], fb = new int[1];
            GLES30.glGenTextures(2, t, 0);
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, t[0]);
            ByteBuffer bb = ByteBuffer.allocateDirect(blocks.length); bb.put(blocks).position(0);
            GLES30.glCompressedTexImage2D(GLES30.GL_TEXTURE_2D, 0, glFmt, w, h, 0, blocks.length, bb);
            int err = GLES30.glGetError();
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MIN_FILTER, GLES30.GL_NEAREST);
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MAG_FILTER, GLES30.GL_NEAREST);
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, t[1]);
            GLES30.glTexStorage2D(GLES30.GL_TEXTURE_2D, 1, GLES30.GL_RGBA8, w, h);
            GLES30.glGenFramebuffers(1, fb, 0); GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, fb[0]);
            GLES30.glFramebufferTexture2D(GLES30.GL_FRAMEBUFFER, GLES30.GL_COLOR_ATTACHMENT0, GLES30.GL_TEXTURE_2D, t[1], 0);
            int prog = program("#version 300 es\nout vec2 uv; void main(){ vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1)); uv = p; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }",
                    "#version 300 es\nprecision highp float; in vec2 uv; uniform sampler2D s; out vec4 o; void main(){ vec4 c = texture(s, uv); o = vec4(c.rgb * c.a, c.a); }");
            if (err == 0 && prog != 0 && GLES30.glCheckFramebufferStatus(GLES30.GL_FRAMEBUFFER) == GLES30.GL_FRAMEBUFFER_COMPLETE) {
                GLES30.glViewport(0, 0, w, h); GLES30.glUseProgram(prog);
                GLES30.glActiveTexture(GLES30.GL_TEXTURE0); GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, t[0]);
                GLES30.glDrawArrays(GLES30.GL_TRIANGLE_STRIP, 0, 4);
                ByteBuffer px = ByteBuffer.allocateDirect(w * h * 4);
                GLES30.glReadPixels(0, 0, w, h, GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, px);
                px.position(0); out = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888); out.copyPixelsFromBuffer(px);
            } else Log.w(TAG, "GPU decode of format 0x" + Integer.toHexString(glFmt) + " failed: GL error " + err);
            GLES30.glDeleteFramebuffers(1, fb, 0); GLES30.glDeleteTextures(2, t, 0); if (prog != 0) GLES30.glDeleteProgram(prog);
        }
        EGL14.eglMakeCurrent(dpy, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
        if (surf != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(dpy, surf);
        if (ctx != EGL14.EGL_NO_CONTEXT) EGL14.eglDestroyContext(dpy, ctx);
        return out;
    }
    private static int program(String vs, String fs) {
        int p = GLES30.glCreateProgram(), a = shader(GLES30.GL_VERTEX_SHADER, vs), b = shader(GLES30.GL_FRAGMENT_SHADER, fs);
        if (a == 0 || b == 0) return 0;
        GLES30.glAttachShader(p, a); GLES30.glAttachShader(p, b); GLES30.glLinkProgram(p);
        int[] ok = new int[1]; GLES30.glGetProgramiv(p, GLES30.GL_LINK_STATUS, ok, 0);
        GLES30.glDeleteShader(a); GLES30.glDeleteShader(b);
        return ok[0] != 0 ? p : 0;
    }
    private static int shader(int type, String src) {
        int s = GLES30.glCreateShader(type); GLES30.glShaderSource(s, src); GLES30.glCompileShader(s);
        int[] ok = new int[1]; GLES30.glGetShaderiv(s, GLES30.GL_COMPILE_STATUS, ok, 0);
        if (ok[0] == 0) { Log.w(TAG, GLES30.glGetShaderInfoLog(s)); GLES30.glDeleteShader(s); return 0; }
        return s;
    }
}
