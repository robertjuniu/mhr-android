package org.nx2a.rise;

import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import android.util.Log;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.TreeMap;

/** The import, first step (the study: outputs/LAUNCHER_ESTUDO.md): the player's prod.keys, checked and kept in the app's internal storage only, and their game
 *  files (XCI or NSP, through Android's file picker, read where they are) listed: each NCA's header decrypted with header_key (AES-128-XTS, sectors of 0x200,
 *  Nintendo's big-endian tweak) says its title and kind, so the launcher can say whether the base game, the update and the DLC are there. The conversion that
 *  follows (RomFS, the rewritten modules, the shaders) is the porter's on the PC for now */
final class GameFiles {
    static final long BASE = 0x0100B04011742000L, PATCH = 0x0100B04011742800L;
    final Context ctx; final Model m;
    private volatile String summary; private volatile boolean busy, hasBase;
    private volatile List<Uri> picked = new ArrayList<>();

    GameFiles(Context c, Model m) { ctx = c; this.m = m; }
    boolean busy() { return busy; }
    String summary() { return summary; }   // (null until the player picks files)
    boolean readyToConvert() { return !busy && hasBase && !picked.isEmpty(); }
    List<Uri> pickedUris() { return new ArrayList<>(picked); }

    // ---------------- prod.keys ----------------
    String importKeys(Uri uri) {
        Map<String, String> k = new LinkedHashMap<>();
        try (InputStream in = ctx.getContentResolver().openInputStream(uri); BufferedReader r = new BufferedReader(new InputStreamReader(in, StandardCharsets.US_ASCII))) {
            int n = 0;
            for (String l; (l = r.readLine()) != null && n < 4000; n++) {
                int e = l.indexOf('='); if (e <= 0) continue;
                String name = l.substring(0, e).trim().toLowerCase(Locale.ROOT), v = l.substring(e + 1).trim().toLowerCase(Locale.ROOT);
                if (name.matches("[a-z0-9_]{3,64}") && v.matches("[0-9a-f]{32,128}")) k.put(name, v);
            }
        } catch (IOException | RuntimeException e) { return Tr.s("Não foi possível ler o arquivo", "Could not read the file"); }
        String hk = k.get("header_key"); int kak = 0, tkek = 0;
        for (String n : k.keySet()) { if (n.startsWith("key_area_key_application_")) kak++; if (n.startsWith("titlekek_")) tkek++; }
        if (hk == null || hk.length() != 64 || kak == 0) return Tr.s("Esse arquivo não parece um prod.keys (falta header_key ou key_area_key_application)", "This file does not look like a prod.keys (no header_key or key_area_key_application)");
        File out = m.keys(); out.getParentFile().mkdirs();
        try (FileOutputStream f = new FileOutputStream(out)) { for (Map.Entry<String, String> e : k.entrySet()) f.write((e.getKey() + " = " + e.getValue() + "\n").getBytes(StandardCharsets.US_ASCII)); }
        catch (IOException e) { return Tr.s("Não foi possível guardar as chaves", "Could not store the keys"); }
        Log.i(GameAssets.TAG, "prod.keys imported: " + k.size() + " keys");   // (never the keys themselves)
        return Tr.s("Chaves importadas: " + kak + " de aplicação, " + tkek + " titlekek", "Keys imported: " + kak + " application, " + tkek + " titlekek");
    }
    private byte[] headerKey() {
        try (BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(m.keys()), StandardCharsets.US_ASCII))) {
            for (String l; (l = r.readLine()) != null; ) if (l.startsWith("header_key")) return hex(l.substring(l.indexOf('=') + 1).trim());
        } catch (IOException ignored) { }
        return null;
    }
    static byte[] hex(String s) { byte[] b = new byte[s.length() / 2]; for (int i = 0; i < b.length; i++) b[i] = (byte) Integer.parseInt(s.substring(2 * i, 2 * i + 2), 16); return b; }

    // ---------------- XCI / NSP ----------------
    void inspect(List<Uri> uris, Runnable done) {
        if (busy) return; busy = true; hasBase = false; picked = new ArrayList<>(uris);
        summary = Tr.s("Lendo ", "Reading ") + uris.size() + (uris.size() == 1 ? Tr.s(" arquivo…", " file…") : Tr.s(" arquivos…", " files…"));
        new Thread(() -> {
            byte[] hk = headerKey();
            TreeMap<Long, Integer> titles = new TreeMap<>(); List<String> names = new ArrayList<>(); long bytes = 0; int bad = 0;
            for (Uri u : uris) {
                String name = displayName(u); names.add(name);
                try (FileInputStream in = new ParcelFileDescriptor.AutoCloseInputStream(ctx.getContentResolver().openFileDescriptor(u, "r"))) {   // (closes the descriptor once, as its owner: fdsan)
                    FileChannel ch = in.getChannel(); bytes += ch.size();
                    List<long[]> ncas = new ArrayList<>();
                    if ("HEAD".equals(str(read(ch, 0x100, 4)))) {   // XCI: the root HFS0's "secure" partition holds the game's NCAs
                        ByteBuffer h = read(ch, 0x130, 16); long root = h.getLong(0);
                        for (long[] part : hfs0(ch, root)) if (part[2] == 1) ncas.addAll(hfs0(ch, part[0]));
                    } else if ("PFS0".equals(str(read(ch, 0, 4)))) ncas.addAll(pfs0(ch, 0));
                    else { bad++; continue; }
                    for (long[] e : ncas) {
                        if (e[1] < 0xC00 || hk == null) continue;
                        byte[] hd = Xts.decrypt(hk, readBytes(ch, e[0], 0x400));
                        if (hd == null || hd[0x200] != 'N' || hd[0x201] != 'C' || hd[0x202] != 'A') continue;
                        int kind = hd[0x205]; long tid = ByteBuffer.wrap(hd, 0x210, 8).order(ByteOrder.LITTLE_ENDIAN).getLong();
                        if (kind == 1) titles.merge(tid, 1, Integer::sum);   // Meta: one per title in the file
                    }
                } catch (IOException | RuntimeException ex) { bad++; Log.w(GameAssets.TAG, "inspect: " + name, ex); }
            }
            int dlc = 0; boolean base = false, patch = false, other = false;
            for (long t : titles.keySet()) { if (t == BASE) base = true; else if (t == PATCH) patch = true; else if ((t & ~0xFFFL) == ((BASE ^ 0x1000L) & ~0xFFFL)) dlc++; else other = true; }
            hasBase = base;
            String yes = Tr.s("sim", "yes"), no = Tr.s("não", "no");
            summary = String.format(Tr.num(), Tr.s("%d arquivo%s, %s: jogo base %s · atualização %s · %d DLC%s", "%d file%s, %s: base game %s · update %s · %d DLC%s"), uris.size(), uris.size() == 1 ? "" : "s", Model.gb(bytes),
                    base ? yes : no, patch ? yes : no, dlc, bad > 0 ? " · " + bad + Tr.s(bad == 1 ? " ilegível" : " ilegíveis", " unreadable") : "");
            busy = false; done.run();
        }, "launcher-inspect").start();
    }
    private String displayName(Uri u) {
        try (Cursor c = ctx.getContentResolver().query(u, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) { if (c != null && c.moveToFirst()) return c.getString(0); } catch (RuntimeException ignored) { }
        return u.getLastPathSegment();
    }
    /** HFS0 at off → {absolute offset, size, 1 if named "secure"} */
    static List<long[]> hfs0(FileChannel ch, long off) throws IOException {
        ByteBuffer h = read(ch, off, 16); List<long[]> out = new ArrayList<>();
        if (!"HFS0".equals(str(h))) return out;
        int n = h.getInt(4), st = h.getInt(8); if (n < 0 || n > 4096 || st < 0 || st > 1 << 20) return out;
        ByteBuffer t = read(ch, off + 16, n * 0x40 + st); long data = off + 16 + n * 0x40L + st;
        for (int i = 0; i < n; i++) { long o = t.getLong(i * 0x40), s = t.getLong(i * 0x40 + 8); int no = t.getInt(i * 0x40 + 16);
            out.add(new long[]{data + o, s, "secure".equals(cstr(t, n * 0x40 + no)) ? 1 : 0}); }
        return out;
    }
    static List<long[]> pfs0(FileChannel ch, long off) throws IOException {
        ByteBuffer h = read(ch, off, 16); List<long[]> out = new ArrayList<>();
        int n = h.getInt(4), st = h.getInt(8); if (n < 0 || n > 4096 || st < 0 || st > 1 << 20) return out;
        ByteBuffer t = read(ch, off + 16, n * 0x18 + st); long data = off + 16 + n * 0x18L + st;
        for (int i = 0; i < n; i++) { long o = t.getLong(i * 0x18), s = t.getLong(i * 0x18 + 8); String nm = cstr(t, n * 0x18 + t.getInt(i * 0x18 + 16));
            if (nm.endsWith(".nca")) out.add(new long[]{data + o, s, 0}); }
        return out;
    }
    static ByteBuffer read(FileChannel ch, long off, int n) throws IOException { return ByteBuffer.wrap(readBytes(ch, off, n)).order(ByteOrder.LITTLE_ENDIAN); }
    static byte[] readBytes(FileChannel ch, long off, int n) throws IOException {
        ByteBuffer b = ByteBuffer.allocate(n); while (b.hasRemaining()) { if (ch.read(b, off + b.position()) < 0) throw new IOException("short read"); } return b.array();
    }
    static String str(ByteBuffer b) { return new String(b.array(), 0, 4, StandardCharsets.US_ASCII); }
    static String cstr(ByteBuffer b, int at) { int e = at; while (e < b.limit() && b.get(e) != 0) e++; return new String(b.array(), at, Math.max(0, e - at), StandardCharsets.US_ASCII); }

}
