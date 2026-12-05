package org.nx2a.rise;

import android.content.Context;
import android.net.Uri;
import android.util.Log;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import org.json.JSONObject;

/** The player's own Vulkan driver: an AdrenoTools package (.zip with meta.json and the driver's library, the format Turnip builds ship in) unpacked into
 *  <internal files>/drivers/user/; drivers/active.txt ("lib=", "dir=") makes the game try it first (front_android.cumul.c driver_load, gfx_vk_core.cumul.c
 *  vk_init), and the APK's Turnip stays as the fallback. Only lib*.so and meta.json come out of the archive, by their base names */
final class Drivers {
    static final long MAX_LIB = 96L << 20, MAX_TOTAL = 256L << 20;
    final File root, user, active;
    private JSONObject meta;

    Drivers(File filesDir) { root = new File(filesDir, "drivers"); user = new File(root, "user"); active = new File(root, "active.txt"); }

    boolean imported() { return meta() != null; }
    boolean active() { return active.isFile() && imported(); }
    JSONObject meta() {
        if (meta == null) try { meta = new JSONObject(new String(java.nio.file.Files.readAllBytes(new File(user, "meta.json").toPath()), StandardCharsets.UTF_8)); } catch (Exception e) { meta = null; }
        return meta;
    }
    String label() {
        JSONObject m = meta(); if (m == null) return null;
        String n = m.optString("name", "Driver"), v = m.optString("driverVersion", m.optString("packageVersion", "")), a = m.optString("author", "");
        return n + (v.isEmpty() ? "" : " · " + v) + (a.isEmpty() ? "" : " · " + a);
    }
    boolean setActive(boolean on) {
        if (!on) return !active.exists() || active.delete();
        JSONObject m = meta(); if (m == null) return false;
        try (FileOutputStream f = new FileOutputStream(active)) { f.write(("lib=" + m.optString("libraryName") + "\ndir=" + user.getAbsolutePath() + "/\n").getBytes(StandardCharsets.UTF_8)); return true; }
        catch (IOException e) { return false; }
    }
    /** What the last game start did with it (log.txt's vk_init lines), or null */
    static String lastRun(File ext) {
        byte[] b = new byte[96 << 10]; int n;
        try (FileInputStream in = new FileInputStream(new File(ext, "log.txt"))) { n = Math.max(0, in.read(b)); } catch (IOException e) { return null; }
        String s = new String(b, 0, n, StandardCharsets.UTF_8);
        if (s.contains("the player's own (")) return Tr.s("Usado na última partida", "Used in the last session");
        if (s.contains("[RED] the player's driver")) return Tr.s("Falhou na última partida: o jogo usou o Turnip do app", "Failed in the last session: the game used the built-in Turnip");
        return null;
    }

    /** → the message for the player */
    String importZip(Context ctx, Uri uri) {
        File tmp = new File(root, "user.new"); delete(tmp); tmp.mkdirs();
        byte[] metaBytes = null; long total = 0;
        try (InputStream raw = ctx.getContentResolver().openInputStream(uri); ZipInputStream z = new ZipInputStream(raw)) {
            for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                if (e.isDirectory()) continue;
                String name = e.getName(); name = name.substring(name.lastIndexOf('/') + 1);
                if (name.equals("meta.json")) { metaBytes = read(z, 64 << 10); continue; }
                if (!name.matches("lib[A-Za-z0-9_.+\\-]{1,96}\\.so")) continue;   // (by base name only: no path from the archive is used)
                File out = new File(tmp, name); long n = 0; byte[] buf = new byte[1 << 16];
                try (FileOutputStream f = new FileOutputStream(out)) { for (int k; (k = z.read(buf)) > 0; ) { n += k; total += k; if (n > MAX_LIB || total > MAX_TOTAL) throw new IOException("too big"); f.write(buf, 0, k); } }
            }
        } catch (IOException | RuntimeException e) { delete(tmp); return Tr.s("Não foi possível ler esse .zip", "Could not read this .zip"); }
        if (metaBytes == null) { delete(tmp); return Tr.s("Não é um pacote de driver: falta o meta.json", "Not a driver package: no meta.json"); }
        JSONObject m; String lib;
        try { m = new JSONObject(new String(metaBytes, StandardCharsets.UTF_8)); lib = m.getString("libraryName"); } catch (Exception e) { delete(tmp); return Tr.s("O meta.json do pacote não pôde ser lido", "The package's meta.json could not be read"); }
        File so = new File(tmp, lib);
        if (!lib.matches("lib[A-Za-z0-9_.+\\-]{1,96}\\.so") || !so.isFile()) { delete(tmp); return Tr.s("O pacote não traz a biblioteca que o meta.json indica (", "The package does not have the library its meta.json names (") + lib + ")"; }
        if (!arm64Elf(so)) { delete(tmp); return Tr.s("A biblioteca do pacote não é para arm64", "The package's library is not for arm64"); }
        try (FileOutputStream f = new FileOutputStream(new File(tmp, "meta.json"))) { f.write(metaBytes); } catch (IOException e) { delete(tmp); return Tr.s("Não foi possível guardar o driver", "Could not store the driver"); }
        boolean was = active.isFile();
        File old = new File(root, "user.old"); delete(old);
        if (user.exists() && !user.renameTo(old)) { delete(tmp); return Tr.s("Não foi possível trocar o driver", "Could not switch the driver"); }
        if (!tmp.renameTo(user)) { old.renameTo(user); delete(tmp); return Tr.s("Não foi possível guardar o driver", "Could not store the driver"); }
        delete(old); meta = null;
        setActive(true);
        Log.i(GameAssets.TAG, "driver imported: " + label() + (was ? " (replacing the last one)" : ""));
        return Tr.s("Driver importado: ", "Driver imported: ") + m.optString("name", lib);
    }
    static boolean arm64Elf(File f) {   // ELF, 64-bit, little-endian, e_machine EM_AARCH64 (183)
        byte[] h = new byte[20];
        try (FileInputStream in = new FileInputStream(f)) { if (in.read(h) != 20) return false; } catch (IOException e) { return false; }
        return h[0] == 0x7f && h[1] == 'E' && h[2] == 'L' && h[3] == 'F' && h[4] == 2 && h[5] == 1 && (h[18] & 0xff) == 183 && h[19] == 0;
    }
    private static byte[] read(InputStream in, int max) throws IOException {
        ByteArrayOutputStream o = new ByteArrayOutputStream(); byte[] b = new byte[8192];
        for (int k; (k = in.read(b)) > 0; ) { o.write(b, 0, k); if (o.size() > max) throw new IOException("too big"); }
        return o.toByteArray();
    }
    static void delete(File f) { File[] k = f.listFiles(); if (k != null) for (File c : k) delete(c); f.delete(); }
}
